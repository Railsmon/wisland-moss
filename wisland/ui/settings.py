# -*- coding: utf-8 -*-
"""可视化设置中心（参考现代桌面设置界面，替代直接编辑 JSON）。"""
from __future__ import annotations

import copy
import os
import time
import traceback
from typing import Callable

from PySide6 import QtCore, QtGui, QtWidgets

from ..core.bg import run_bg, ui
from ..core.config import CONFIG_PATH, DATA_DIR, DEFAULTS, cfg
from .anim import Spring
from .settings_meta import TABS, TIPS_BY_KEYWORD
from ..core.mem import trim_working_set
from .compact import draw_battery_ring, draw_tomato
from .theme import (THEME_NAMES, UI_FONT, G, W, apply_mode, auto_second, icon_font,
                    settings_palette, theme, ui_font)
from .widgets import IconButton, PillButton, fmt_bytes

Qt = QtCore.Qt


class _Pal:
    """设置中心色板：默认跟随灵动岛皮肤；也可在设置里单独固定为浅色 / 深色。"""

    def __init__(self):
        self.refresh()

    def refresh(self):
        from ..core.config import cfg as _cfg
        for k, v in settings_palette(_cfg.get("ui.settings_theme", "follow")).items():
            setattr(self, k, v)


P = _Pal()


class _DownloadSignals(QtCore.QObject):
    """后台下载线程 → 主线程的进度通道（跨线程 emit 会自动排队）。"""

    progress = QtCore.Signal(int, int, float)     # 已下载字节 / 总字节（0=未知）/ 速度
    finished = QtCore.Signal(str)                 # 本地文件路径
    failed = QtCore.Signal(str, bool)             # 错误文本 / 是否为"用户取消"


def _mix(color: QtGui.QColor, other: QtGui.QColor, t: float) -> QtGui.QColor:
    t = max(0.0, min(1.0, t))
    return QtGui.QColor(
        round(color.red() + (other.red() - color.red()) * t),
        round(color.green() + (other.green() - color.green()) * t),
        round(color.blue() + (other.blue() - color.blue()) * t),
        round(color.alpha() + (other.alpha() - color.alpha()) * t))


class _DownloadBar(QtWidgets.QWidget):
    """下载进度条（自绘，跟随设置中心色板，圆角与卡片一致）。

    - 已知总量：Spring 平滑推进，右上角显示「27% · 3.2 MB/s」
    - 总量未知：不确定态，亮条左右扫动
    - 完成：整条转成功色并显示「已完成 · 校验通过」
    """

    H = 46

    def __init__(self, parent=None):
        super().__init__(parent)
        self.setFixedHeight(self.H)
        self.setSizePolicy(QtWidgets.QSizePolicy.Policy.Expanding, QtWidgets.QSizePolicy.Policy.Fixed)
        self._name = ""
        self._meta = ""
        self._target = 0.0
        self._v = Spring(0.0, 420, 0.86, 0.002)
        self._unknown = True          # 总量未知 / 不显示百分比
        self._phase = 0.0
        self._state = "idle"          # idle / run / done / fail
        self._t = QtCore.QTimer(self, interval=16, timeout=self._tick)
        self._last = time.perf_counter()

    # ---------- 状态 ----------
    def start(self, name: str):
        self._name = name
        self._meta = "正在连接…"
        self._target = 0.0
        self._unknown = True
        self._phase = 0.0
        self._state = "run"
        self._v.snap(0.0)
        self._kick()

    def set_progress(self, received: int, total: int, speed: float):
        if total and total > 0:
            self._unknown = False
            self._target = max(0.0, min(1.0, received / total))
            self._v.to(self._target)
            self._meta = f"{int(round(self._target * 100))}%   ·   {fmt_bytes(speed, True)}"
            self.setToolTip(f"已下载 {fmt_bytes(received)} / {fmt_bytes(total)}")
        else:
            self._unknown = True
            self._meta = f"{fmt_bytes(speed, True)}   ·   {fmt_bytes(received)}"
            self.setToolTip(f"已下载 {fmt_bytes(received)}")
        if self._state != "run":
            self._state = "run"
            self._kick()
        self.update()

    def finish(self, ok: bool = True, text: str = ""):
        self._state = "done" if ok else "fail"
        self._unknown = False
        if ok:
            self._target = 1.0
            self._v.to(1.0)
            self._meta = "已完成   ·   校验通过"
        else:
            self._meta = text or "已停止"
        self._kick()
        self.update()

    def reset(self):
        self._t.stop()
        self._name = ""
        self._meta = ""
        self._target = 0.0
        self._v.snap(0.0)
        self._phase = 0.0
        self._unknown = True
        self._state = "idle"
        self.update()

    # ---------- 动画 ----------
    def _kick(self):
        if not self._t.isActive():
            self._last = time.perf_counter()
            self._t.start()

    def _tick(self):
        now = time.perf_counter()
        dt = min(0.05, now - self._last)
        self._last = now
        self._v.step(dt)
        if self._unknown or self._state == "run":
            self._phase = (self._phase + dt * 0.55) % 1.0
        self.update()
        if self._v.rest and not self._unknown and self._state != "run":
            self._t.stop()

    # ---------- 绘制 ----------
    def paintEvent(self, _e):
        p = QtGui.QPainter(self)
        p.setRenderHint(QtGui.QPainter.RenderHint.Antialiasing)
        p.setRenderHint(QtGui.QPainter.RenderHint.TextAntialiasing)
        w = float(self.width())
        h = float(self.height())
        if w <= 1:
            return

        # 顶部一行：文件名（左）+ 百分比/速度（右）
        meta = self._meta
        mf = ui_font(11.5, W.Medium, num=True)
        p.setFont(mf)
        mwid = QtGui.QFontMetrics(mf).horizontalAdvance(meta) + 4
        if self._state == "done":
            mc = QtGui.QColor(P.ok)
        elif self._state == "fail":
            mc = QtGui.QColor(P.text3)
        else:
            mc = QtGui.QColor(P.text2)
        p.setPen(mc)
        p.drawText(QtCore.QRectF(w - mwid - 1, 0, mwid, 18),
                   Qt.AlignmentFlag.AlignRight | Qt.AlignmentFlag.AlignVCenter, meta)

        nf = ui_font(12.5, W.DemiBold)
        p.setFont(nf)
        p.setPen(QtGui.QColor(P.text1))
        nwid = max(24.0, w - mwid - 14)
        name = QtGui.QFontMetrics(nf).elidedText(self._name or "更新包",
                                                Qt.TextElideMode.ElideMiddle, int(nwid))
        p.drawText(QtCore.QRectF(0, 0, nwid, 18),
                   Qt.AlignmentFlag.AlignLeft | Qt.AlignmentFlag.AlignVCenter, name)

        # 轨道 + 填充
        bh = 6.0
        tr = QtCore.QRectF(0, h - bh - 6, w, bh)
        rad = bh / 2
        track = QtGui.QPainterPath()
        track.addRoundedRect(tr, rad, rad)
        p.fillPath(track, QtGui.QColor(P.seg_bg))

        v = max(0.0, min(1.0, self._v.x))
        if self._state == "done":
            v = 1.0
        accent = QtGui.QColor(P.ok if self._state == "done" else P.accent)
        grad = QtGui.QLinearGradient(tr.left(), 0, tr.right(), 0)
        grad.setColorAt(0.0, accent)
        grad.setColorAt(1.0, _mix(accent, QtGui.QColor("#ffffff"), 0.22))

        p.save()
        p.setClipPath(track)
        if self._unknown and self._state == "run":
            # 不确定态：30% 宽的亮条往返扫动
            seg = w * 0.30
            span = w + seg
            x = self._phase * span - seg
            fr = QtCore.QRectF(x, tr.y(), seg, bh)
            fade = QtGui.QLinearGradient(fr.left(), 0, fr.right(), 0)
            c0 = QtGui.QColor(accent)
            c0.setAlpha(0)
            c1 = QtGui.QColor(accent)
            c1.setAlpha(235)
            fade.setColorAt(0.0, c0)
            fade.setColorAt(0.5, c1)
            fade.setColorAt(1.0, c0)
            p.fillRect(fr, fade)
        elif v > 0.0005:
            fw = max(bh, w * v)
            p.fillRect(QtCore.QRectF(0, tr.y(), fw, bh), grad)
            if self._state == "run" and v < 0.999:
                # 前沿一点高光，让推进有"流动感"
                p.fillRect(QtCore.QRectF(max(0.0, fw - 14), tr.y(), 14, bh),
                           QtGui.QColor(255, 255, 255, 38))
        p.restore()

        if self._state == "run" and not self._unknown:
            # 轨道内极淡的百分比刻度感：仅在条够宽时画一个 1px 的顶部内描边
            p.setPen(QtGui.QPen(QtGui.QColor(255, 255, 255, 26), 1))
            p.drawLine(QtCore.QPointF(tr.left() + rad, tr.top() + 0.5),
                       QtCore.QPointF(tr.right() - rad, tr.top() + 0.5))


def _card_frame() -> QtWidgets.QFrame:
    f = QtWidgets.QFrame()
    f.setObjectName("scard")
    f.setStyleSheet(f"#scard{{background:{P.card};border:1px solid {P.border};border-radius:12px}}")
    return f


def _sep() -> QtWidgets.QFrame:
    line = QtWidgets.QFrame()
    line.setFixedHeight(1)
    line.setStyleSheet(f"background:{P.border};border:none")
    return line


def _section_label(text: str) -> QtWidgets.QLabel:
    lbl = QtWidgets.QLabel(text)
    lbl.setFont(ui_font(12, W.Medium))
    lbl.setStyleSheet(f"color:{P.text2};background:transparent;padding-left:2px")
    return lbl


class ToggleSwitch(QtWidgets.QWidget):
    toggled = QtCore.Signal(bool)

    def __init__(self, checked: bool = False, parent=None):
        super().__init__(parent)
        self._checked = bool(checked)
        self.setFixedSize(44, 24)
        self.setCursor(Qt.CursorShape.PointingHandCursor)

    def isChecked(self) -> bool:
        return self._checked

    def setChecked(self, on: bool):
        on = bool(on)
        if on != self._checked:
            self._checked = on
            self.update()

    def mouseReleaseEvent(self, e):
        if e.button() == Qt.MouseButton.LeftButton and self.rect().contains(e.position().toPoint()):
            self._checked = not self._checked
            self.update()
            self.toggled.emit(self._checked)

    def paintEvent(self, e):
        p = QtGui.QPainter(self)
        p.setRenderHint(QtGui.QPainter.RenderHint.Antialiasing)
        r = QtCore.QRectF(self.rect())
        p.setPen(Qt.PenStyle.NoPen)
        p.setBrush(QtGui.QColor(P.toggle if self._checked else P.off))
        p.drawRoundedRect(r, r.height() / 2, r.height() / 2)
        d = r.height() - 4
        x = r.right() - d - 2 if self._checked else r.x() + 2
        p.setBrush(QtGui.QColor("#ffffff"))
        p.drawEllipse(QtCore.QRectF(x, r.y() + 2, d, d))


class ChevronCombo(QtWidgets.QComboBox):
    """带可见下拉箭头的下拉框（系统箭头在玻璃底色上几乎看不见，自己画一个）。"""

    def paintEvent(self, e):
        super().paintEvent(e)
        p = QtGui.QPainter(self)
        p.setRenderHint(QtGui.QPainter.RenderHint.Antialiasing, True)
        pen = QtGui.QPen(QtGui.QColor(P.text3), 1.6)
        pen.setCapStyle(Qt.PenCapStyle.RoundCap)
        p.setPen(pen)
        cx, cy = self.width() - 12.0, self.height() / 2.0 - 1.0
        p.drawPolyline(QtGui.QPolygonF([
            QtCore.QPointF(cx - 3.6, cy - 1.8),
            QtCore.QPointF(cx, cy + 1.9),
            QtCore.QPointF(cx + 3.6, cy - 1.8),
        ]))
        p.end()


class SegGroup(QtWidgets.QWidget):
    changed = QtCore.Signal(str)

    def __init__(self, items: list[tuple[str, str]], current: str = "", parent=None):
        super().__init__(parent)
        self.items = items
        self.current = current or (items[0][0] if items else "")
        self.setFixedHeight(32)
        self.setObjectName("segGroup")
        self.setAttribute(Qt.WidgetAttribute.WA_StyledBackground, True)
        self._btns: dict[str, QtWidgets.QPushButton] = {}
        lay = QtWidgets.QHBoxLayout(self)
        lay.setContentsMargins(3, 3, 3, 3)
        lay.setSpacing(2)
        self.setStyleSheet(f"#segGroup{{background:{P.seg_bg};border:1px solid {P.seg_border};border-radius:9px}}")
        for k, label in items:
            b = QtWidgets.QPushButton(label)
            b.setCursor(Qt.CursorShape.PointingHandCursor)
            b.setFixedHeight(26)
            b.setFont(ui_font(12, W.Medium))
            b.clicked.connect(lambda _=False, key=k: self.set_current(key, emit=True))
            lay.addWidget(b)
            self._btns[k] = b
        self._refresh()

    def set_current(self, key: str, emit: bool = False):
        if key not in self._btns:
            return
        self.current = key
        self._refresh()
        if emit:
            self.changed.emit(key)

    def _refresh(self):
        for k, b in self._btns.items():
            on = k == self.current
            b.setStyleSheet(
                f"QPushButton{{background:{P.seg_on if on else 'transparent'};"
                f"color:{P.text1 if on else P.text2};"
                f"border:{'1px solid ' + P.seg_border if on else 'none'};"
                f"font-weight:{'600' if on else '400'};border-radius:7px;padding:0 12px}}"
                f"QPushButton:hover{{color:{P.text1}}}"
            )


class Stepper(QtWidgets.QWidget):
    changed = QtCore.Signal(int)

    def __init__(self, value: int, lo: int, hi: int, step: int = 1, suffix: str = "", parent=None):
        super().__init__(parent)
        self.value = int(value)
        self.lo, self.hi, self.step = lo, hi, step
        self.suffix = suffix
        self.setFixedHeight(30)
        btn_style = (
            f"QPushButton{{background:{P.seg_bg};border:1px solid {P.border};border-radius:14px;"
            f"color:{P.text1};font-weight:600}}"
            f"QPushButton:hover{{background:{P.hover}}}"
        )
        b_dec = QtWidgets.QPushButton("−")
        b_inc = QtWidgets.QPushButton("+")
        for b in (b_dec, b_inc):
            b.setFixedSize(28, 28)
            b.setCursor(Qt.CursorShape.PointingHandCursor)
            b.setStyleSheet(btn_style)

        box = QtWidgets.QWidget()
        box.setObjectName("stepperBox")
        box.setAttribute(Qt.WidgetAttribute.WA_StyledBackground, True)
        box.setMinimumWidth(84)
        box.setFixedHeight(28)
        box.setStyleSheet(
            f"#stepperBox{{background:{P.seg_bg};border:1px solid {P.border};border-radius:8px}}"
        )
        box_lay = QtWidgets.QHBoxLayout(box)
        box_lay.setContentsMargins(8, 0, 8, 0)
        box_lay.setSpacing(3)

        self.edit = QtWidgets.QLineEdit()
        self.edit.setAlignment(Qt.AlignmentFlag.AlignCenter if not suffix else Qt.AlignmentFlag.AlignRight | Qt.AlignmentFlag.AlignVCenter)
        self.edit.setFont(ui_font(12.5, W.Medium, num=True))
        self.edit.setValidator(QtGui.QIntValidator(min(0, lo), max(hi, 999999), self))
        self.edit.setFrame(False)
        self.edit.setStyleSheet(f"QLineEdit{{background:transparent;border:none;color:{P.text1};padding:0}}")
        self.edit.setMinimumWidth(36)
        self.edit.editingFinished.connect(self._commit_edit)
        self.edit.returnPressed.connect(self.edit.clearFocus)
        box_lay.addWidget(self.edit, 1)

        if suffix:
            suf = QtWidgets.QLabel(suffix)
            suf.setFont(ui_font(11.5, W.Medium))
            suf.setStyleSheet(f"color:{P.text2};background:transparent;border:none")
            box_lay.addWidget(suf)

        b_dec.clicked.connect(lambda: self._bump(-self.step))
        b_inc.clicked.connect(lambda: self._bump(self.step))
        lay = QtWidgets.QHBoxLayout(self)
        lay.setContentsMargins(0, 0, 0, 0)
        lay.setSpacing(6)
        lay.addWidget(b_dec)
        lay.addWidget(box)
        lay.addWidget(b_inc)
        self._update_text()

    def _bump(self, delta: int):
        nv = max(self.lo, min(self.hi, self.value + delta))
        if nv != self.value:
            self.value = nv
            self._update_text()
            self.changed.emit(self.value)

    def _commit_edit(self):
        txt = self.edit.text().strip()
        try:
            raw = int(txt)
        except ValueError:
            self._update_text()
            return
        nv = max(self.lo, min(self.hi, raw))
        changed = nv != self.value
        self.value = nv
        self._update_text()
        if changed:
            self.changed.emit(self.value)

    def _update_text(self):
        self.edit.setText(str(self.value))


def _setting_row(title: str, control: QtWidgets.QWidget, sub: str = "") -> QtWidgets.QWidget:
    w = QtWidgets.QWidget()
    w.setStyleSheet("background:transparent")
    t = QtWidgets.QLabel(title)
    t.setFont(ui_font(13.5, W.Medium))
    t.setStyleSheet(f"color:{P.text1};background:transparent")
    left = QtWidgets.QVBoxLayout()
    left.setContentsMargins(0, 0, 0, 0)
    left.setSpacing(2)
    left.addWidget(t)
    if sub:
        s = QtWidgets.QLabel(sub)
        s.setFont(ui_font(11.5))
        s.setStyleSheet(f"color:{P.text2};background:transparent")
        s.setWordWrap(True)
        left.addWidget(s)
    lay = QtWidgets.QHBoxLayout(w)
    lay.setContentsMargins(16, 12, 16, 12)
    lay.setSpacing(12)
    lay.addLayout(left, 1)
    lay.addWidget(control, 0, Qt.AlignmentFlag.AlignVCenter)
    return w


def _build_card(rows: list[QtWidgets.QWidget]) -> QtWidgets.QFrame:
    card = _card_frame()
    lay = QtWidgets.QVBoxLayout(card)
    lay.setContentsMargins(0, 0, 0, 0)
    lay.setSpacing(0)
    for i, row in enumerate(rows):
        if i > 0:
            lay.addWidget(_sep())
        lay.addWidget(row)
    return card


def _detect_app_path(kind: str) -> str:
    """自动识别常见应用的安装路径（QQ / 微信 / 邮件客户端）。
    依次尝试：注册表 -> 常见安装目录 -> 正在运行的进程（psutil）。返回空串表示未找到。"""
    import winreg

    if kind == "qq":
        regs = [
            (winreg.HKEY_LOCAL_MACHINE, r"SOFTWARE\WOW6432Node\Tencent\QQNT", ("InstallDir", "ExePath", "Path")),
            (winreg.HKEY_LOCAL_MACHINE, r"SOFTWARE\Tencent\QQNT", ("InstallDir", "ExePath", "Path")),
            (winreg.HKEY_CURRENT_USER, r"SOFTWARE\Tencent\QQNT", ("InstallDir", "ExePath", "Path")),
        ]
        exes = ("QQ.exe",)
        paths = (
            r"C:\Program Files\Tencent\QQNT\QQ.exe",
            r"C:\Program Files (x86)\Tencent\QQ\Bin\QQ.exe",
            r"%LOCALAPPDATA%\Programs\QQ\QQ.exe",
        )
    elif kind == "wechat":
        regs = [
            (winreg.HKEY_LOCAL_MACHINE, r"SOFTWARE\WOW6432Node\Tencent\WeChat", ("InstallPath", "InstallDir")),
            (winreg.HKEY_LOCAL_MACHINE, r"SOFTWARE\Tencent\WeChat", ("InstallPath", "InstallDir")),
            (winreg.HKEY_CURRENT_USER, r"SOFTWARE\Tencent\WeChat", ("InstallPath", "InstallDir")),
        ]
        exes = ("Weixin.exe", "WeChat.exe")
        paths = (
            r"C:\Program Files\Tencent\Weixin\Weixin.exe",
            r"C:\Program Files (x86)\Tencent\WeChat\WeChat.exe",
            r"C:\Program Files\Tencent\WeChat\WeChat.exe",
            r"%LOCALAPPDATA%\Programs\WeChat\WeChat.exe",
        )
    elif kind == "mail":
        regs = [
            (winreg.HKEY_LOCAL_MACHINE, r"SOFTWARE\WOW6432Node\Clients\Mail\Mozilla Thunderbird", ("",)),
            (winreg.HKEY_LOCAL_MACHINE, r"SOFTWARE\Clients\Mail\Mozilla Thunderbird", ("",)),
        ]
        exes = ("thunderbird.exe",)
        paths = (
            r"C:\Program Files\Mozilla Thunderbird\thunderbird.exe",
            r"C:\Program Files (x86)\Mozilla Thunderbird\thunderbird.exe",
        )
    else:
        return ""

    def _isfile(p: str) -> bool:
        try:
            return os.path.isfile(os.path.expandvars(p))
        except Exception:  # noqa: BLE001
            return False

    # 1) 注册表
    for root, key, vals in regs:
        try:
            with winreg.OpenKey(root, key) as k:
                for v in vals:
                    try:
                        val = winreg.QueryValueEx(k, v)[0] if v else None
                    except OSError:
                        val = None
                    if not val:
                        continue
                    d = os.path.expandvars(str(val).strip().strip('"'))
                    if d.lower().endswith(".exe") and _isfile(d):
                        return d
                    for e in exes:
                        cand = os.path.join(d, e)
                        if _isfile(cand):
                            return cand
        except OSError:
            pass

    # 2) 常见安装路径
    for p in paths:
        if _isfile(p):
            return os.path.expandvars(p)

    # 3) 运行中的进程
    try:
        import psutil
        target = {e.lower() for e in exes}
        for proc in psutil.process_iter(["name", "exe"]):
            try:
                info = proc.info
                if (info.get("name") or "").lower() in target and info.get("exe") and _isfile(info["exe"]):
                    return info["exe"]
            except Exception:  # noqa: BLE001
                continue
    except Exception:  # noqa: BLE001
        pass
    return ""


class IslandPreviewBanner(QtWidgets.QWidget):
    """图四同款「岛上显示」预览胶囊：直观展示收起态启用的状态组件。"""

    def __init__(self, parent=None):
        super().__init__(parent)
        self.setFixedHeight(58)

    def paintEvent(self, e):
        p = QtGui.QPainter(self)
        p.setRenderHint(QtGui.QPainter.RenderHint.Antialiasing)
        r = QtCore.QRectF(self.rect())
        p.setPen(QtGui.QPen(QtGui.QColor(P.border), 1))
        p.setBrush(QtGui.QColor(P.card))
        p.drawRoundedRect(r, 12, 12)

        items = [
            ("time", True),
            ("weather", bool(cfg.get("island.show_weather", True))),
            ("wireless", bool(cfg.get("island.show_wireless", True))),
            ("pc", bool(cfg.get("island.show_pc_battery", True))),
            ("pomo", bool(cfg.get("island.show_pomodoro", True))),
        ]
        show_time = bool(cfg.get("island.show_time", True))
        pill_w = 56 + (54 if show_time else 0) + (54 if items[1][1] else 0) + (56 if items[2][1] else 0) + (
            48 if items[3][1] else 0) + (62 if items[4][1] else 0)
        pill_w = max(140.0, min(r.width() - 32, pill_w))
        pr = QtCore.QRectF((r.width() - pill_w) / 2, 12, pill_w, 34)
        # 胶囊用灵动岛当前主题的玻璃底，和真实收起态保持一致；透明度 0% 时不画底与边框
        ga = max(0.0, min(1.0, float(theme.glass_alpha())))
        if ga > 0.002:
            p.save()
            p.setOpacity(ga)
            p.setBrush(theme.tint_brush(pr))
            p.setPen(QtGui.QPen(theme.rim_top(), 1))
            p.drawRoundedRect(pr, 17, 17)
            p.restore()

        x = pr.x() + 14
        cy = pr.center().y()
        if show_time:
            p.setFont(ui_font(13, W.Bold, num=True))
            p.setPen(theme.text())
            p.drawText(QtCore.QRectF(x, pr.y(), 46, pr.height()), Qt.AlignmentFlag.AlignVCenter, "22:50")
            x += 50
        if items[1][1]:
            p.setFont(icon_font(12))
            p.setPen(theme.sem("warn"))
            p.drawText(QtCore.QRectF(x, pr.y(), 16, pr.height()), Qt.AlignmentFlag.AlignCenter, G.SUN)
            p.setFont(ui_font(12, W.Medium, num=True))
            p.setPen(theme.text2())
            p.drawText(QtCore.QRectF(x + 18, pr.y(), 28, pr.height()), Qt.AlignmentFlag.AlignVCenter, "14°")
            x += 50
        if items[2][1]:
            draw_battery_ring(p, QtCore.QRectF(x, cy - 10, 20, 20), 41, G.HEADSET)
            p.setFont(ui_font(11, W.DemiBold, num=True))
            p.setPen(theme.sem("warn"))
            p.drawText(QtCore.QRectF(x + 22, pr.y(), 28, pr.height()), Qt.AlignmentFlag.AlignVCenter, "41%")
            x += 54
        if items[3][1]:
            draw_battery_ring(p, QtCore.QRectF(x, cy - 10, 20, 20), 88, G.BATTERY, charging=True)
            p.setFont(ui_font(11, W.DemiBold, num=True))
            p.setPen(theme.sem("ok"))
            p.drawText(QtCore.QRectF(x + 22, pr.y(), 28, pr.height()), Qt.AlignmentFlag.AlignVCenter, "88%")
            x += 50
        if items[4][1]:
            draw_tomato(p, x + 7, cy, 6.5)
            p.setFont(ui_font(11.5, W.DemiBold, num=True))
            p.setPen(theme.sem("danger"))
            p.drawText(QtCore.QRectF(x + 17, pr.y(), 42, pr.height()), Qt.AlignmentFlag.AlignVCenter, "25:00")



class SettingsWindow(QtWidgets.QWidget):
    """可视化的 Wisland 设置中心（按需创建，关闭时销毁释放内存）。"""
    closed = QtCore.Signal()

    def __init__(self, ctx, callbacks: dict[str, Callable]):
        # 必须用 Dialog 窗口类型：普通顶层 QWidget 在「中文名 pythonw 副本」（灵动moss.exe）下
        # 首次 show() 会触发 Qt 6.12 的 Windows 平台崩溃（ucrtbase 0xc0000409），
        # Dialog 窗口类不受影响；显式保留最小化/最大化按钮，外观与原来一致。
        super().__init__(None, QtCore.Qt.WindowType.Dialog
                         | QtCore.Qt.WindowType.WindowMinimizeButtonHint
                         | QtCore.Qt.WindowType.WindowMaximizeButtonHint
                         | QtCore.Qt.WindowType.WindowCloseButtonHint)
        self.ctx = ctx
        self.cb = callbacks
        self.setAttribute(Qt.WidgetAttribute.WA_DeleteOnClose)
        self.setWindowTitle("灵动moss 设置")
        from .icon import app_icon
        self.setWindowIcon(app_icon())
        self.resize(940, 640)
        self.setMinimumSize(840, 560)
        self._root: QtWidgets.QHBoxLayout | None = None
        self._category = "all"
        self._build_ui()
        # 主题切换（手动或自动跟随背景）后整页重建，色板与灵动岛保持一致
        theme.changed.connect(self._on_theme_changed)

    def _on_theme_changed(self):
        if not self.isVisible() or getattr(self, "_suppress_rebuild", False):
            return
        self._build_ui(self._current_tab())

    # ---------- 生命周期守卫 ----------
    def _alive(self) -> bool:
        """窗口是否还活着。WA_DeleteOnClose 之后底层对象已被销毁，回调不能再碰控件。"""
        try:
            import shiboken6
            return bool(shiboken6.isValid(self))
        except Exception:  # noqa: BLE001
            return True

    def _ui(self, fn):
        """主线程回调：窗口已销毁就直接丢弃，避免 RuntimeError 刷屏。"""
        def run():
            if not self._alive():
                return
            try:
                fn()
            except RuntimeError:          # 控件恰好在回调期间被销毁
                pass
        ui(run)

    def _bg(self, fn, on_done=None, on_error=None, kind="net"):
        """后台任务：回调前确认窗口还在（等价 run_bg + 存活检查）。"""
        def safe_done(res):
            if self._alive() and on_done is not None:
                on_done(res)

        def safe_error(e):
            if self._alive() and on_error is not None:
                on_error(e)

        return run_bg(fn, on_done=safe_done if on_done else None,
                      on_error=safe_error if on_error else None, kind=kind)

    def _current_tab(self) -> str:
        idx = self.stack.currentIndex()
        for k, i in self._tab_index.items():
            if i == idx:
                return k
        return ""

    @staticmethod
    def _window_qss() -> str:
        """统一控件外观：滑块、下拉、输入框、滚动条、提示框都跟随时下主题。"""
        return (
            f"QWidget{{font-family:'{UI_FONT}';color:{P.text1}}}"
            f"QToolTip{{background:{P.card};color:{P.text1};border:1px solid {P.border};padding:4px 6px}}"
            f"QSlider::groove:horizontal{{height:4px;border-radius:2px;background:{P.seg_border}}}"
            f"QSlider::sub-page:horizontal{{height:4px;border-radius:2px;background:{P.accent}}}"
            f"QSlider::handle:horizontal{{width:14px;height:14px;margin:-6px 0;border-radius:7px;"
            f"background:{P.card};border:1px solid {P.border}}}"
            f"QSlider::groove:vertical{{width:4px;border-radius:2px;background:{P.seg_border}}}"
            f"QSlider::add-page:vertical{{width:4px;border-radius:2px;background:{P.accent}}}"
            f"QSlider::handle:vertical{{width:14px;height:14px;margin:0 -6px;border-radius:7px;"
            f"background:{P.card};border:1px solid {P.border}}}"
            f"QComboBox{{background:{P.input};border:1px solid {P.border};border-radius:8px;padding:0 10px;color:{P.text1}}}"
            f"QComboBox::drop-down{{border:none;width:18px}}"
            f"QComboBox QAbstractItemView{{background:{P.card};color:{P.text1};border:1px solid {P.border};"
            f"selection-background-color:{P.accent};selection-color:{P.on_accent};outline:none}}"
            f"QLineEdit{{background:{P.input};border:1px solid {P.border};border-radius:8px;padding:0 10px;color:{P.text1}}}"
            f"QLineEdit:focus{{border:1px solid {P.accent}}}"
            "QScrollBar:vertical{width:6px;background:transparent}"
            f"QScrollBar::handle:vertical{{background:{P.scroll};border-radius:3px}}"
            "QScrollBar::add-line:vertical,QScrollBar::sub-line:vertical{height:0}"
            "QScrollBar:horizontal{height:6px;background:transparent}"
            f"QScrollBar::handle:horizontal{{background:{P.scroll};border-radius:3px}}"
        )

    def _build_ui(self, focus: str = "general"):
        """（重新）搭建窗口外壳与当前页。主题变化时只重建外壳 + 当前页，其余页面按需懒建。"""
        P.refresh()
        if self._root is not None:
            while self._root.count():
                it = self._root.takeAt(0)
                w = it.widget()
                if w is not None:
                    w.setParent(None)
                    w.deleteLater()
            QtWidgets.QWidget().setLayout(self._root)  # 丢弃旧布局
            self._root = None
        self.setStyleSheet(self._window_qss())

        # ---- 左侧导航 ----
        sidebar = QtWidgets.QWidget()
        sidebar.setFixedWidth(198)
        sidebar.setStyleSheet(f"background:{P.sidebar};border-right:1px solid {P.border}")
        sb_lay = QtWidgets.QVBoxLayout(sidebar)
        sb_lay.setContentsMargins(10, 14, 10, 14)
        sb_lay.setSpacing(2)

        self._nav_btns: dict[str, QtWidgets.QPushButton] = {}
        self.stack = QtWidgets.QStackedWidget()
        self.stack.setStyleSheet(f"background:{P.content}")

        def add_group(title: str):
            g = QtWidgets.QLabel(title)
            g.setFont(ui_font(11, W.Medium))
            g.setStyleSheet(f"color:{P.text3};background:transparent;padding:8px 8px 3px 8px")
            sb_lay.addWidget(g)

        def add_tab(key: str, glyph: str, title: str, builder: Callable[[], QtWidgets.QWidget]):
            b = QtWidgets.QPushButton(f"  {title}")
            b.setCursor(Qt.CursorShape.PointingHandCursor)
            b.setFixedHeight(34)
            b.setFont(ui_font(13, W.Medium))
            b.setProperty("tab_key", key)
            b.setToolTip(TABS.get(key, {}).get("desc", title))
            b.clicked.connect(lambda _=False, k=key: self.select_tab(k))
            sb_lay.addWidget(b)
            self._nav_btns[key] = b
            # 页面懒建：先放一个空占位，第一次切到该页时才真正搭建（皮肤切换不必重建全部 13 页）
            self._tab_builders[key] = builder
            self._tab_titles[key] = title
            self.stack.addWidget(QtWidgets.QWidget())
            self._tab_index[key] = self.stack.count() - 1
            _ = glyph

        self._tab_index: dict[str, int] = {}
        self._tab_builders: dict[str, Callable[[], QtWidgets.QWidget]] = {}
        self._tab_titles: dict[str, str] = {}
        self._tab_built: set[str] = set()
        tab_defs = {
            "general": (G.GEAR, self._build_general),
            "appearance": (G.PALETTE, self._build_appearance),
            "position": (G.PIN_POS, self._build_position),
            "pages": (G.APPS, self._build_pages),
            "dock": (G.DEVICES, self._build_dock),
            "focus": (G.TIMER, self._build_focus),
            "media_msg": (G.MUSIC, self._build_media_msg),
            "camera": (G.CAMERA, self._build_camera),
            "info": (G.CLOUD, self._build_info),
            "todo_schedule": (G.CALENDAR, self._build_todo_schedule),
            "wireless": (G.BT, self._build_wireless),
            "perf": (G.CPU, self._build_perf),
            "trans_net": (G.TRANSLATE, self._build_trans_net),
            "ai_usage": (G.SLIDERS, self._build_ai_usage),
            "diagnostics": (G.CHECK, self._build_diagnostics),
            "about": (G.GEAR, self._build_about),
        }
        order_cats = ["basic", "advanced", "dev"]
        for cat in order_cats:
            meta_items = sorted(((meta["order"], k) for k, meta in TABS.items()
                                 if meta.get("category") == cat and k in tab_defs), key=lambda x: x[0])
            if not meta_items:
                continue
            add_group({"basic": "常用设置", "advanced": "高级设置", "dev": "开发与诊断"}.get(cat, cat))
            for _order, key in meta_items:
                glyph, builder = tab_defs[key]
                add_tab(key, glyph, TABS[key]["title"], builder)
        sb_lay.addStretch(1)

        root = QtWidgets.QHBoxLayout(self)
        root.setContentsMargins(0, 0, 0, 0)
        root.setSpacing(0)
        root.addWidget(sidebar)
        root.addWidget(self.stack, 1)
        self._root = root
        self.select_tab(focus if focus in self._tab_index else "general")

    def _apply_tooltips(self, page: QtWidgets.QWidget):
        for lbl in page.findChildren(QtWidgets.QLabel):
            txt = lbl.text() or ""
            for kw, tip in TIPS_BY_KEYWORD:
                if kw in txt:
                    lbl.setToolTip(tip)
                    par = lbl.parentWidget()
                    if par is not None:
                        par.setToolTip(tip)
                    break

    def restore_page_defaults(self, key: str):
        """只重置当前页面对应的配置段，不覆盖无关设置；可正常重新读取旧配置。"""
        sections = list(TABS.get(key, {}).get("sections") or [])
        if not sections:
            return
        for section in sections:
            if section in DEFAULTS:
                cfg.set(section, copy.deepcopy(DEFAULTS[section]), save=False)
        cfg.save()
        try:
            self.cb["reload_cfg"]()
        except Exception:  # noqa: BLE001
            pass
        self._build_ui(key)

    def _ensure_page(self, key: str):
        """首次切到某页时才搭建它；皮肤切换后旧页面全部作废，按需重建。"""
        if key in self._tab_built:
            return
        idx = self._tab_index[key]
        sc = QtWidgets.QScrollArea()
        sc.setWidgetResizable(True)
        sc.setFrameShape(QtWidgets.QFrame.Shape.NoFrame)
        sc.setStyleSheet(f"QScrollArea{{background:{P.content};border:none}}")
        inner = QtWidgets.QWidget()
        inner.setStyleSheet(f"background:{P.content}")
        v = QtWidgets.QVBoxLayout(inner)
        v.setContentsMargins(24, 20, 24, 24)
        v.setSpacing(14)
        meta = TABS.get(key, {})
        head_row = QtWidgets.QHBoxLayout()
        head_row.setContentsMargins(0, 0, 0, 0)
        head_row.setSpacing(10)
        hdr = QtWidgets.QLabel(self._tab_titles.get(key, ""))
        hdr.setFont(ui_font(20, W.Bold))
        hdr.setStyleSheet(f"color:{P.text1};background:transparent;padding-bottom:2px")
        head_row.addWidget(hdr)
        head_row.addStretch(1)
        if meta.get("sections"):
            reset_btn = self._btn("恢复本页默认值")
            reset_btn.setToolTip("只重置当前页面对应的配置段，不影响其他设置和个人数据；可先在「通用」里备份配置。")
            reset_btn.clicked.connect(lambda _=False, k=key: self._confirm_restore_defaults(k))
            head_row.addWidget(reset_btn)
        v.addLayout(head_row)
        desc = meta.get("desc") or ""
        if desc:
            dl = QtWidgets.QLabel(desc)
            dl.setFont(ui_font(12.5))
            dl.setWordWrap(True)
            dl.setStyleSheet(f"color:{P.text2};background:transparent;padding-bottom:6px")
            v.addWidget(dl)
        page = self._tab_builders[key]()
        self._apply_tooltips(page)
        v.addWidget(page)
        v.addStretch(1)
        sc.setWidget(inner)
        old = self.stack.widget(idx)
        self.stack.removeWidget(old)
        self.stack.insertWidget(idx, sc)
        if old is not None:
            old.deleteLater()
        self._tab_built.add(key)

    def _confirm_restore_defaults(self, key: str):
        meta = TABS.get(key, {})
        ans = QtWidgets.QMessageBox.question(
            self, "恢复本页默认值",
            f"确定把「{meta.get('title', key)}」页对应的设置恢复为默认值吗？\n其他页面和个人数据不会受影响。",
            QtWidgets.QMessageBox.StandardButton.Yes | QtWidgets.QMessageBox.StandardButton.No,
            QtWidgets.QMessageBox.StandardButton.No)
        if ans == QtWidgets.QMessageBox.StandardButton.Yes:
            self.restore_page_defaults(key)

    def select_tab(self, key: str):
        if key not in self._tab_index:
            return
        self._ensure_page(key)
        self.stack.setCurrentIndex(self._tab_index[key])
        for k, b in self._nav_btns.items():
            on = k == key
            b.setStyleSheet(
                f"QPushButton{{text-align:left;padding:0 12px;border:none;border-radius:8px;"
                f"background:{P.nav_on if on else 'transparent'};color:{P.text1 if on else P.nav_text}}}"
                f"QPushButton:hover{{background:{P.nav_on if on else P.nav_hover}}}"
            )

    def _line_input(self, value: str, placeholder: str = "", password: bool = False, width: int = 240) -> QtWidgets.QLineEdit:
        ed = QtWidgets.QLineEdit(str(value or ""))
        ed.setPlaceholderText(placeholder)
        ed.setFixedHeight(30)
        ed.setFixedWidth(width)
        if password:
            ed.setEchoMode(QtWidgets.QLineEdit.EchoMode.Password)
        ed.setStyleSheet(f"QLineEdit{{background:{P.input};border:1px solid {P.border};border-radius:8px;padding:0 10px;color:{P.text1}}}")
        return ed

    def _btn(self, text: str, primary: bool = False) -> QtWidgets.QPushButton:
        b = QtWidgets.QPushButton(text)
        b.setFixedHeight(30)
        b.setCursor(Qt.CursorShape.PointingHandCursor)
        b.setFont(ui_font(12, W.Medium))
        if primary:
            dim = P.text2 if hasattr(P, "text2") else P.text1
            b.setStyleSheet(f"QPushButton{{background:{P.accent};color:{P.on_accent};border:none;border-radius:8px;padding:0 14px}}"
                            f"QPushButton:hover{{background:{P.accent_hover}}}"
                            f"QPushButton:disabled{{background:{P.seg_bg};color:{dim};border:1px solid {P.border}}}")
        else:
            b.setStyleSheet(f"QPushButton{{background:{P.seg_bg};color:{P.text1};border:1px solid {P.border};border-radius:8px;padding:0 14px}}"
                            f"QPushButton:hover{{background:{P.hover}}}")
        return b

    # ---------------- 通用 ----------------
    def _build_general(self) -> QtWidgets.QWidget:
        box = QtWidgets.QWidget()
        lay = QtWidgets.QVBoxLayout(box)
        lay.setContentsMargins(0, 0, 0, 0)
        lay.setSpacing(12)

        sw_auto = ToggleSwitch(self.cb["autostart_enabled"]())
        sw_auto.toggled.connect(lambda on: self.cb["set_autostart"](on))
        sw_fs = ToggleSwitch(bool(cfg.get("island.hide_fullscreen", False)))
        sw_fs.toggled.connect(lambda on: cfg.set("island.hide_fullscreen", on))
        sw_cap = ToggleSwitch(bool(cfg.get("island.exclude_from_capture", False)))
        sw_cap.toggled.connect(lambda on: self.ctx.island.set_capture_visible(not on))

        lay.addWidget(_section_label("启动与常规"))
        lay.addWidget(_build_card([
            _setting_row("开机自启", sw_auto),
            _setting_row("全屏时隐藏", sw_fs),
            _setting_row("在截图和录屏中隐藏", sw_cap),
        ]))

        hk_t = self._line_input(cfg.get("hotkeys.toggle", "Ctrl+Alt+I"), "如 Ctrl+Alt+I", width=160)
        hk_tr = self._line_input(cfg.get("hotkeys.translate", "Ctrl+Alt+J"), "如 Ctrl+Alt+J", width=160)
        hk_cb = self._line_input(cfg.get("hotkeys.clipboard", "Ctrl+Alt+V"), "如 Ctrl+Alt+V", width=160)

        def save_hk():
            cfg.set("hotkeys.toggle", hk_t.text().strip(), save=False)
            cfg.set("hotkeys.translate", hk_tr.text().strip(), save=False)
            cfg.set("hotkeys.clipboard", hk_cb.text().strip())
            self.ctx.island.register_hotkeys()

        for ed in (hk_t, hk_tr, hk_cb):
            ed.editingFinished.connect(save_hk)

        lay.addWidget(_section_label("全局快捷键"))
        lay.addWidget(_build_card([
            _setting_row("展开 / 收起灵动岛", hk_t),
            _setting_row("翻译剪贴板", hk_tr),
            _setting_row("打开剪贴板历史", hk_cb),
        ]))

        btn_open_cfg = self._btn("打开配置")
        btn_open_dir = self._btn("打开目录")
        btn_reload = self._btn("重载配置", primary=True)
        btn_open_cfg.clicked.connect(lambda: os.startfile(str(CONFIG_PATH)))  # noqa: S606
        btn_open_dir.clicked.connect(lambda: os.startfile(str(DATA_DIR)))  # noqa: S606
        btn_reload.clicked.connect(self.cb["reload_cfg"])
        act_row = QtWidgets.QWidget()
        al = QtWidgets.QHBoxLayout(act_row)
        al.setContentsMargins(0, 0, 0, 0)
        al.setSpacing(8)
        al.addWidget(btn_open_cfg)
        btn_export = self._btn("导出配置")
        btn_import = self._btn("导入配置")
        btn_export.clicked.connect(self._export_config)
        btn_import.clicked.connect(self._import_config)
        al.addWidget(btn_export)
        al.addWidget(btn_import)
        al.addWidget(btn_open_dir)
        al.addWidget(btn_reload)
        lay.addWidget(_section_label("高级"))
        lay.addWidget(_build_card([_setting_row("配置与数据文件", act_row, "支持导出为 JSON 备份或在新电脑导入同步")]))
        return box

    @staticmethod
    def _config_has_secrets(data: dict) -> bool:
        try:
            if str((data.get("translate") or {}).get("api_key") or "").strip():
                return True
            if str((data.get("weather") or {}).get("api_key") or "").strip():
                return True
            for acct in (data.get("mail") or {}).get("imap") or []:
                if isinstance(acct, dict) and str(acct.get("password") or "").strip():
                    return True
        except Exception:  # noqa: BLE001
            pass
        return False

    def _export_config(self):
        import json
        import tempfile
        p, _ = QtWidgets.QFileDialog.getSaveFileName(
            self, "导出 灵动moss 配置",
            os.path.join(os.path.expanduser("~"), "Desktop", "灵动moss-config.json"),
            "JSON 配置文件 (*.json)",
        )
        if not p:
            return
        try:
            cfg.save()
            if self._config_has_secrets(cfg.data):
                r = QtWidgets.QMessageBox.question(
                    self, "导出包含敏感信息",
                    "当前配置包含翻译/天气 API Key 或邮箱密码等敏感信息。\n"
                    "导出的 JSON 文件会以明文保存这些内容，请妥善保管，不要发给他人。\n\n是否继续导出？")
                if r != QtWidgets.QMessageBox.StandardButton.Yes:
                    return
            # 写同目录临时文件后原子替换，失败不留下半截文件
            out_dir = os.path.dirname(os.path.abspath(p)) or "."
            fd, tmp = tempfile.mkstemp(prefix=".wisland-export-", suffix=".tmp", dir=out_dir)
            try:
                with os.fdopen(fd, "w", encoding="utf-8", newline="\n") as f:
                    json.dump(cfg.data, f, ensure_ascii=False, indent=2)
                    f.flush()
                    os.fsync(f.fileno())
                os.replace(tmp, p)
            finally:
                try:
                    if os.path.exists(tmp):
                        os.unlink(tmp)
                except OSError:
                    pass
            QtWidgets.QMessageBox.information(self, "导出成功", f"配置已导出至：\n{p}")
        except Exception as e:
            QtWidgets.QMessageBox.warning(self, "导出失败", f"无法导出配置：\n{e}")

    def _import_config(self):
        import json
        from ..core.config import ConfigValidationError, validate_and_merge
        p, _ = QtWidgets.QFileDialog.getOpenFileName(
            self, "导入 灵动moss 配置", "", "JSON 配置文件 (*.json)",
        )
        if not p:
            return
        try:
            try:
                with open(p, "r", encoding="utf-8-sig") as f:
                    raw = json.load(f)
            except json.JSONDecodeError as je:
                raise ValueError(f"JSON 语法错误（第 {je.lineno} 行第 {je.colno} 列）：{je.msg}") from None
            except OSError as oe:
                raise ValueError(f"无法读取文件：{oe}") from None
            merged = validate_and_merge(raw)
            # 兼容旧版导出文件：缺少 ui.onboarded 时沿用当前状态，避免导入后重新弹出引导
            ui_raw = raw.get("ui")
            if not isinstance(ui_raw, dict) or "onboarded" not in ui_raw:
                merged.setdefault("ui", {})["onboarded"] = bool(cfg.get("ui.onboarded", True))
            # 先备份当前配置；备份失败则不覆盖当前配置
            backup_path = cfg.backup("import")
            cfg.apply_validated(merged)
            refresh_err = ""
            try:
                if "reload_cfg" in self.cb:
                    self.cb["reload_cfg"]()
                if getattr(self.ctx, "dock", None) is not None:
                    self.ctx.dock.rebuild()
            except Exception as re_err:  # noqa: BLE001
                refresh_err = f"{type(re_err).__name__}: {re_err}"
                traceback.print_exc()
            if refresh_err:
                QtWidgets.QMessageBox.warning(
                    self, "导入成功（部分刷新失败）",
                    f"配置已保存并备份，但通知运行中的服务时出错：\n{refresh_err}\n\n"
                    "请重启 灵动moss 确保全部设置生效。\n"
                    f"导入前配置备份：\n{backup_path}")
            else:
                QtWidgets.QMessageBox.information(
                    self, "导入成功", f"配置已导入并立即生效。\n导入前配置已备份至：\n{backup_path}")
        except ConfigValidationError as ve:
            errs = list(ve.errors or [])
            shown = "\n".join(f"• {e}" for e in errs[:8])
            more = f"\n…另有 {len(errs) - 8} 项" if len(errs) > 8 else ""
            QtWidgets.QMessageBox.warning(
                self, "导入失败", f"配置文件校验未通过，当前配置保持不变：\n\n{shown}{more}")
        except Exception as e:
            QtWidgets.QMessageBox.warning(
                self, "导入失败", f"无法导入配置，当前配置保持不变：\n{e}")

    # ---------------- 外观 ----------------
    @staticmethod
    def _icon_choices() -> list[tuple[str, str]]:
        """可选符号（Segoe Fluent Icons 码位 + 中文名）。"""
        return [
            (G.HOME, "主页"), (G.APPS, "九宫格"), (G.SPEED, "火箭 / 速度"), (G.MESSAGE, "消息"),
            (G.CLOUD, "云 / 天气"), (G.CPU, "芯片 / 性能"), (G.CLIP, "剪贴板"), (G.TRANSLATE, "翻译"),
            (G.TASKS, "清单 / 待办"), (G.CALENDAR, "日历"), (G.TIMER, "计时 / 专注"), (G.GEAR, "齿轮 / 设置"),
            (G.SUN, "太阳"), (G.STOCK, "股票"), (G.MUSIC, "音乐"), (G.IMAGE, "图片"),
            (G.BELL, "铃铛"), (G.POWER, "电源"), (G.FOLDER, "文件夹"), (G.MONITOR, "显示器"),
        ]

    def _icon_dialog(self):
        import shutil
        nav = self.ctx.island.nav
        glyphs = dict(cfg.get("icon.glyphs") or {})
        sel: dict[str, str] = {k: str(v or "") for k, v in glyphs.items()}
        dlg = QtWidgets.QDialog(self)
        dlg.setWindowTitle("自定义图标")
        dlg.setStyleSheet(self._window_qss())
        outer = QtWidgets.QVBoxLayout(dlg)
        outer.setContentsMargins(16, 14, 16, 14)
        outer.setSpacing(10)
        tip = QtWidgets.QLabel("每个页面两种换法：下拉里挑一个内置符号，或「选图片」用你自己的 PNG / JPG / ICO。"
                               "「默认」和「清除」都表示用原图标。改完点确定立即生效。")
        tip.setWordWrap(True)
        tip.setStyleSheet(f"color:{P.text2};background:transparent")
        outer.addWidget(tip)

        body = QtWidgets.QWidget()
        form = QtWidgets.QGridLayout(body)
        form.setContentsMargins(0, 0, 6, 0)
        form.setHorizontalSpacing(10)
        form.setVerticalSpacing(4)
        combos: dict[str, QtWidgets.QComboBox] = {}
        labels = {k: lb for k, _g, lb in nav.items}

        def _img_path(val: str):
            return (DATA_DIR / "icons" / val[4:]) if val.startswith("img:") else None

        def _refresh(prev: QtWidgets.QLabel, key: str, glyph: str, cb: QtWidgets.QComboBox):
            val = sel.get(key) or ""
            pm_path = _img_path(val)
            if pm_path is not None and pm_path.exists():
                pm = QtGui.QPixmap(str(pm_path))
                if not pm.isNull():
                    prev.setPixmap(pm.scaled(20, 20, Qt.AspectRatioMode.KeepAspectRatio,
                                             Qt.TransformationMode.SmoothTransformation))
                    prev.setText("")
                    return
            prev.setPixmap(QtGui.QPixmap())
            prev.setText(cb.currentData() or glyph)

        for i, (key, glyph, label) in enumerate(nav.items):
            prev = QtWidgets.QLabel()
            prev.setFixedSize(24, 24)
            prev.setFont(icon_font(14))
            prev.setAlignment(Qt.AlignmentFlag.AlignCenter)
            prev.setStyleSheet(f"color:{P.accent};background:transparent")
            name = QtWidgets.QLabel(label)
            name.setFont(ui_font(12.5, W.Medium))
            name.setFixedWidth(62)
            name.setStyleSheet(f"color:{P.text1};background:transparent")
            cb = QtWidgets.QComboBox()
            opts = [("", "默认")] + self._icon_choices()
            for gval, text in opts:
                cb.addItem(text, gval)
            cur = sel.get(key) or ""
            for j, (gval, _t) in enumerate(opts):
                if gval == cur:
                    cb.setCurrentIndex(j)
                    break
            cb.setFont(ui_font(12))
            cb.setFixedHeight(30)
            btn_img = self._btn("选图片…")
            btn_img.setFixedHeight(26)
            btn_clr = self._btn("清除")
            btn_clr.setFixedHeight(26)

            def _on_combo(_i=0, k=key, p=prev, c=cb, g=glyph):
                sel[k] = str(c.currentData() or "")
                _refresh(p, k, g, c)

            def _pick(k=key, p=prev, c=cb, g=glyph):
                pth, _flt = QtWidgets.QFileDialog.getOpenFileName(
                    dlg, f"为「{labels.get(k, k)}」选择图标", "",
                    "图标图片 (*.png *.jpg *.jpeg *.ico *.bmp *.svg)")
                if not pth:
                    return
                dest_dir = DATA_DIR / "icons"
                dest_dir.mkdir(parents=True, exist_ok=True)
                ext = os.path.splitext(pth)[1].lower() or ".png"
                dest = dest_dir / f"{k}{ext}"
                try:
                    shutil.copyfile(pth, dest)
                except Exception as e:  # noqa: BLE001
                    QtWidgets.QMessageBox.warning(dlg, "复制失败", f"无法写入图标目录：\n{e}")
                    return
                sel[k] = f"img:{dest.name}"
                c.blockSignals(True)
                c.setCurrentIndex(0)
                c.blockSignals(False)
                _refresh(p, k, g, c)

            def _clear(k=key, p=prev, c=cb, g=glyph):
                sel[k] = ""
                c.blockSignals(True)
                c.setCurrentIndex(0)
                c.blockSignals(False)
                _refresh(p, k, g, c)

            cb.currentIndexChanged.connect(_on_combo)
            btn_img.clicked.connect(_pick)
            btn_clr.clicked.connect(_clear)
            combos[key] = cb
            form.addWidget(prev, i, 0)
            form.addWidget(name, i, 1)
            form.addWidget(cb, i, 2)
            row_btn_box = QtWidgets.QWidget()
            rl = QtWidgets.QHBoxLayout(row_btn_box)
            rl.setContentsMargins(0, 0, 0, 0)
            rl.setSpacing(6)
            rl.addWidget(btn_img)
            rl.addWidget(btn_clr)
            form.addWidget(row_btn_box, i, 3)
            _refresh(prev, key, glyph, cb)

        form.setColumnStretch(2, 1)
        form.setRowStretch(len(nav.items), 1)
        scroll = QtWidgets.QScrollArea()
        scroll.setWidgetResizable(True)
        scroll.setFrameShape(QtWidgets.QFrame.Shape.NoFrame)
        scroll.setHorizontalScrollBarPolicy(Qt.ScrollBarPolicy.ScrollBarAlwaysOff)
        scroll.setWidget(body)
        outer.addWidget(scroll, 1)

        row_btn = QtWidgets.QWidget()
        bl = QtWidgets.QHBoxLayout(row_btn)
        bl.setContentsMargins(0, 2, 0, 0)
        bl.setSpacing(8)
        bl.addStretch(1)
        btn_cancel = self._btn("取消")
        btn_ok = self._btn("确定", primary=True)
        btn_cancel.clicked.connect(dlg.reject)
        btn_ok.clicked.connect(dlg.accept)
        bl.addWidget(btn_cancel)
        bl.addWidget(btn_ok)
        outer.addWidget(row_btn)
        dlg.resize(600, 600)

        if dlg.exec():
            new = {k: v for k, v in sel.items() if v}
            cfg.set("icon.glyphs", new)
            nav.update()

    def _build_appearance(self) -> QtWidgets.QWidget:
        from .theme import theme
        box = QtWidgets.QWidget()
        lay = QtWidgets.QVBoxLayout(box)
        lay.setContentsMargins(0, 0, 0, 0)
        lay.setSpacing(12)

        seg_theme = SegGroup(THEME_NAMES, cfg.get("island.theme", "auto"))
        seg_theme.changed.connect(lambda m: (cfg.set("island.theme", m), apply_mode(m)))

        # 设置界面自己的浅色 / 深色模式：默认跟随灵动岛皮肤
        seg_ui = SegGroup([("follow", "跟随皮肤"), ("light", "浅色"), ("dark", "深色")],
                          cfg.get("ui.settings_theme", "follow"))

        def _set_ui_theme(m: str):
            cfg.set("ui.settings_theme", m)
            self._build_ui(self._current_tab())   # 只重建外壳 + 当前页

        seg_ui.changed.connect(_set_ui_theme)

        seg_mode = SegGroup([("hover", "悬停展开"), ("always", "常驻展开"), ("never", "长关")],
                            self.ctx.island.expand_mode())
        seg_mode.changed.connect(self.ctx.island.set_expand_mode)

        sw_strip = ToggleSwitch(self.ctx.island.edge_strip)
        sw_strip.toggled.connect(self.ctx.island.set_edge_strip)
        sw_pt = ToggleSwitch(self.ctx.island.passthrough())
        sw_pt.toggled.connect(self.ctx.island.set_passthrough)

        def _cfg_int(key: str, default: int) -> int:
            try:
                v = cfg.get(key)
                return default if v is None else int(v)
            except Exception:  # noqa: BLE001
                return default

        sw_hover_delay = ToggleSwitch(_cfg_int("island.hover_expand_ms", 200) > 0)

        def _on_hover_delay(on: bool):
            if on:
                if _cfg_int("island.hover_expand_ms", 0) <= 0:
                    cfg.set("island.hover_expand_ms", 200)
            else:
                cfg.set("island.hover_expand_ms", 0)

        sw_hover_delay.toggled.connect(_on_hover_delay)

        sw_collapse_delay = ToggleSwitch(_cfg_int("island.collapse_delay_ms", 320) > 0)

        def _on_collapse_delay(on: bool):
            if on:
                if _cfg_int("island.collapse_delay_ms", 0) <= 0:
                    cfg.set("island.collapse_delay_ms", 240)
            else:
                cfg.set("island.collapse_delay_ms", 0)

        sw_collapse_delay.toggled.connect(_on_collapse_delay)
        sw_glass_dyn = ToggleSwitch(bool(cfg.get("island.glass_dynamic", True)))
        sw_glass_dyn.toggled.connect(self.ctx.island.set_glass_dynamic)
        sw_glass = ToggleSwitch(bool(cfg.get("island.glass_enabled", True)))
        sw_glass.toggled.connect(self.ctx.island.set_glass_enabled)

        def _set_fps(key: str, v: int):
            cfg.set(key, int(v))
            self.ctx.island.retune_fps()

        sw_idle_low = ToggleSwitch(_cfg_int("island.fps_idle", 24) <= 36)
        sw_idle_low.toggled.connect(lambda on: _set_fps("island.fps_idle", 24 if on else 60))
        sw_media_low = ToggleSwitch(_cfg_int("island.fps_media", 30) <= 45)
        sw_media_low.toggled.connect(lambda on: _set_fps("island.fps_media", 30 if on else 60))
        sw_fps_active = ToggleSwitch(_cfg_int("island.fps_active", 60) >= 50)
        sw_fps_active.toggled.connect(lambda on: _set_fps("island.fps_active", 60 if on else 30))
        sw_hover = ToggleSwitch(bool(cfg.get("island.hover_anim", True)))
        sw_hover.toggled.connect(lambda on: (cfg.set("island.hover_anim", on), self.ctx.island._kick()))
        sw_hint = ToggleSwitch(bool(cfg.get("island.hints", True)))
        sw_hint.toggled.connect(lambda on: self.ctx.island.set_hints(on))

        st_cycle = Stepper(int(cfg.get("island.auto_cycle_s") or 0), 0, 600, 10, "秒")
        st_cycle.changed.connect(lambda v: cfg.set("island.auto_cycle_s", v))
        sw_always_pet = ToggleSwitch(bool(cfg.get("island.always_show_pet", False)))
        sw_always_info = ToggleSwitch(bool(cfg.get("island.always_show_info", False)))

        def _on_always_pet(on: bool):
            cfg.set("island.always_show_pet", bool(on))
            if on:
                cfg.set("island.always_show_info", False)
            sw_always_info.setChecked(False)
            self.ctx.island._kick()

        def _on_always_info(on: bool):
            cfg.set("island.always_show_info", bool(on))
            if on:
                cfg.set("island.always_show_pet", False)
            sw_always_pet.setChecked(False)
            self.ctx.island._kick()

        sw_always_pet.toggled.connect(_on_always_pet)
        sw_always_info.toggled.connect(_on_always_info)

        seg_shape = SegGroup([("capsule", "胶囊"), ("notch", "刘海")], self.ctx.island.shape)
        seg_shape.changed.connect(self.ctx.island.set_shape)

        # 岛体大小滑块（75% ~ 125%）
        size_wrap = QtWidgets.QWidget()
        sl = QtWidgets.QHBoxLayout(size_wrap)
        sl.setContentsMargins(0, 0, 0, 0)
        sl.setSpacing(8)
        size_slider = QtWidgets.QSlider(Qt.Orientation.Horizontal)
        size_slider.setRange(75, 125)
        size_slider.setValue(round(float(cfg.get("island.scale") or 1.0) * 100))
        size_slider.setFixedWidth(180)
        size_lbl = QtWidgets.QLabel(f"{size_slider.value()}%")
        size_lbl.setFixedWidth(40)
        size_lbl.setFont(ui_font(12.5, W.Medium, num=True))
        size_lbl.setStyleSheet(f"color:{P.text1}")
        btn_reset = self._btn("恢复默认")
        size_slider.valueChanged.connect(lambda v: (size_lbl.setText(f"{v}%"),
                                                     self.ctx.island.set_scale(v / 100.0)))
        btn_reset.clicked.connect(lambda: size_slider.setValue(100))
        sl.addWidget(size_slider)
        sl.addWidget(size_lbl)
        sl.addWidget(btn_reset)

        # 玻璃透明度：所有皮肤（自动 / 浅深 / 预设 / 自定义）共用同一套逻辑
        glass_val = cfg.get("skin.glass_alpha", 255)
        glass_val = int(glass_val if glass_val is not None else 255)
        glass_slider = QtWidgets.QSlider(Qt.Orientation.Horizontal)
        glass_slider.setRange(0, 255)
        glass_slider.setValue(max(0, min(255, glass_val)))
        glass_slider.setFixedWidth(180)
        glass_lbl = QtWidgets.QLabel(f"{round(glass_slider.value() / 255 * 100)}%")
        glass_lbl.setFixedWidth(38)
        glass_lbl.setFont(ui_font(12.5, W.Medium, num=True))
        glass_lbl.setStyleSheet(f"color:{P.text1}")
        glass_wrap = QtWidgets.QWidget()
        gwl = QtWidgets.QHBoxLayout(glass_wrap)
        gwl.setContentsMargins(0, 0, 0, 0)
        gwl.setSpacing(8)
        gwl.addWidget(glass_slider)
        gwl.addWidget(glass_lbl)

        def _glass_changed(v: int):
            glass_lbl.setText(f"{round(v / 255 * 100)}%")
            cfg.set("skin.glass_alpha", int(v))
            theme.set_glass_alpha(int(v))

        glass_slider.valueChanged.connect(_glass_changed)

        lay.addWidget(_section_label("样式与交互"))
        lay.addWidget(_build_card([
            _setting_row("皮肤", seg_theme),
            _setting_row("玻璃透明度", glass_wrap),
            _setting_row("设置界面外观", seg_ui),
            _setting_row("展开方式", seg_mode),
            _setting_row("收起时显示极简细边", sw_strip),
            _setting_row("可穿透模式", sw_pt),
            _setting_row("功能提示", sw_hint),
        ]))

        # ---- 自定义皮肤：基调 / 主色（可渐变）（选中「皮肤 → 自定义」时生效）----
        custom = cfg.get("skin.custom") or {}
        seg_base = SegGroup([("dark", "深色基调"), ("light", "浅色基调")], custom.get("base", "dark"))
        color_state = {"start": custom.get("accent") or "#3b82f6"}

        def _auto_end() -> str:
            """没指定第二色时，用和 theme 同一套规则派生，保证预览与实际一致。"""
            return auto_second(color_state["start"])

        color_state["end"] = custom.get("accent2") or ""

        sw_grad = ToggleSwitch(bool(custom.get("gradient", True)))

        chip = QtWidgets.QLabel()
        chip.setFixedSize(52, 22)
        btn_start = self._btn("起始色")
        btn_end = self._btn("结束色")
        color_wrap = QtWidgets.QWidget()
        cwl = QtWidgets.QHBoxLayout(color_wrap)
        cwl.setContentsMargins(0, 0, 0, 0)
        cwl.setSpacing(8)

        def _paint_chip():
            c1 = color_state["start"]
            c2 = color_state["end"] or _auto_end()
            if sw_grad.isChecked():
                body = (f"background:qlineargradient(x1:0,y1:0,x2:1,y2:0, stop:0 {c1}, stop:1 {c2});")
            else:
                body = f"background:{c1};"
            chip.setStyleSheet(f"{body}border-radius:11px;border:1px solid {P.border}")

        _paint_chip()
        cwl.addWidget(chip)
        cwl.addWidget(btn_start)
        cwl.addWidget(btn_end)

        def _apply_custom():
            cfg.set("skin.custom.base", seg_base.current, save=False)
            cfg.set("skin.custom.accent", color_state["start"], save=False)
            cfg.set("skin.custom.accent2", color_state["end"], save=False)
            cfg.set("skin.custom.gradient", bool(sw_grad.isChecked()), save=False)
            self._suppress_rebuild = True
            try:
                if cfg.get("island.theme", "auto") != "custom":
                    seg_theme.set_current("custom", emit=True)    # 动手改参数就顺手切到自定义皮肤
                else:
                    apply_mode("custom")
            finally:
                self._suppress_rebuild = False

        seg_base.changed.connect(lambda _k: _apply_custom())

        def _on_grad(on: bool):
            _paint_chip()
            _apply_custom()

        sw_grad.toggled.connect(_on_grad)

        def _pick_color(which: str):
            cur = color_state[which] or (_auto_end() if which == "end" else "#3b82f6")
            from .colorpicker import ColorPicker
            dlg = ColorPicker(self, P, "起始色" if which == "start" else "结束色", cur)
            if dlg.exec():
                color_state[which] = dlg.color().name()
                _paint_chip()
                _apply_custom()
                self._build_ui(self._current_tab())      # 让设置窗口自己的强调色也跟上

        btn_start.clicked.connect(lambda: _pick_color("start"))
        btn_end.clicked.connect(lambda: _pick_color("end"))

        lay.addWidget(_section_label("自定义皮肤"))
        lay.addWidget(_build_card([
            _setting_row("基调", seg_base),
            _setting_row("主色", color_wrap, "当前项底块、强调图标、开关与滑块都跟随这个颜色"),
            _setting_row("主色渐变", sw_grad),
        ]))
        lay.addWidget(_section_label("岛体外观"))
        lay.addWidget(_build_card([
            _setting_row("形状", seg_shape),
            _setting_row("岛体大小", size_wrap),
        ]))

        # ---- 图标与样式：大小 / 底块 / 逐页换符号 ----
        seg_icon_style = SegGroup([("none", "无底"), ("circle", "圆形"), ("pill", "药丸")],
                                  cfg.get("icon.style", "none"))
        seg_icon_style.changed.connect(
            lambda k: (cfg.set("icon.style", k), self.ctx.island.nav.update()))

        icon_wrap = QtWidgets.QWidget()
        il = QtWidgets.QHBoxLayout(icon_wrap)
        il.setContentsMargins(0, 0, 0, 0)
        il.setSpacing(8)
        icon_slider = QtWidgets.QSlider(Qt.Orientation.Horizontal)
        icon_slider.setRange(80, 130)
        icon_slider.setValue(round(float(cfg.get("icon.size") or 1.0) * 100))
        icon_slider.setFixedWidth(180)
        icon_lbl = QtWidgets.QLabel(f"{icon_slider.value()}%")
        icon_lbl.setFixedWidth(40)
        icon_lbl.setFont(ui_font(12.5, W.Medium, num=True))
        icon_lbl.setStyleSheet(f"color:{P.text1}")
        btn_icon_reset = self._btn("恢复默认")
        icon_slider.valueChanged.connect(
            lambda v: (icon_lbl.setText(f"{v}%"),
                       cfg.set("icon.size", v / 100.0),
                       self.ctx.island.nav.update()))
        btn_icon_reset.clicked.connect(lambda: icon_slider.setValue(100))
        il.addWidget(icon_slider)
        il.addWidget(icon_lbl)
        il.addWidget(btn_icon_reset)

        btn_glyph = self._btn("逐个设置…")
        btn_glyph.clicked.connect(self._icon_dialog)

        lay.addWidget(_section_label("图标与样式"))
        lay.addWidget(_build_card([
            _setting_row("图标大小", icon_wrap),
            _setting_row("图标底块", seg_icon_style),
            _setting_row("自定义图标", btn_glyph),
        ]))
        lay.addWidget(_section_label("动画与采样"))
        lay.addWidget(_build_card([
            _setting_row("毛玻璃效果", sw_glass, "开启：实时采集并模糊身后画面，通透美观但更耗资源；关闭：改用轻量半透明底，提高性能"),
            _setting_row("鼠标悬停过渡动画", sw_hover, "鼠标滑到收起态灵动岛上时柔光高亮并轻微放大"),
            _setting_row("悬停延迟展开", sw_hover_delay, "开启后悬停约 0.2 秒再展开；关闭即碰到就展开"),
            _setting_row("移开延迟收起", sw_collapse_delay, "开启后移开约 0.24 秒再收起；关闭立即收起"),
            _setting_row("空闲降帧", sw_idle_low, "收起静止时降到 24fps 省电；关闭保持 60fps"),
            _setting_row("播放降帧", sw_media_low, "音乐 / 字幕 / 提醒时降到 30fps 省一半 CPU；关闭保持 60fps"),
            _setting_row("高帧率动画", sw_fps_active, "展开、悬停、拖动时的动画上限 60fps；关闭限制为 30fps"),
            _setting_row("毛玻璃动态刷新", sw_glass_dyn, "实时跟随身后的画面变化；关闭后只在展开 / 切页 / 换形状时采一帧，明显更省电"),
        ]))
        sw_cycle_auto = ToggleSwitch(bool(cfg.get("island.compact_auto_cycle", True)))
        sw_cycle_auto.toggled.connect(lambda on: (cfg.set("island.compact_auto_cycle", on),
                                                 cfg.set("island.auto_cycle_s", int(cfg.get("island.auto_cycle_s") or 30) if on else 0)))
        seg_default = SegGroup([("clock", "常驻信息"), ("pet", "小形象"), ("music", "媒体")],
                               str(cfg.get("island.compact_default_view", "clock") or "clock"))
        seg_default.changed.connect(lambda v: (cfg.set("island.compact_default_view", v),
                                               self.ctx.island.compact.set_view(v)))
        sw_notice = ToggleSwitch(bool(cfg.get("island.compact_notice_override", True)))
        sw_notice.toggled.connect(lambda on: cfg.set("island.compact_notice_override", on))
        seg_restore = SegGroup([("previous", "恢复之前内容"), ("default", "回到默认内容")],
                               str(cfg.get("island.compact_restore", "previous") or "previous"))
        seg_restore.changed.connect(lambda v: cfg.set("island.compact_restore", v))

        prio_names = [("notification", "临时通知"), ("subtitle", "实时字幕"), ("media", "媒体播放"),
                      ("focus", "专注计时"), ("idle", "常驻信息")]
        prio_map = dict(prio_names)
        prio_box = QtWidgets.QWidget()
        prio_lay = QtWidgets.QVBoxLayout(prio_box)
        prio_lay.setContentsMargins(16, 8, 16, 8)
        prio_lay.setSpacing(4)

        def _prio_list() -> list[str]:
            raw = cfg.get("island.compact_priority")
            keys = [p for p, _ in prio_names]
            cur = [p for p in (raw if isinstance(raw, list) else []) if p in keys]
            return cur + [p for p in keys if p not in cur]

        def _move_prio(index: int, delta: int):
            cur = _prio_list()
            j = index + delta
            if not (0 <= index < len(cur) and 0 <= j < len(cur)):
                return
            cur[index], cur[j] = cur[j], cur[index]
            cfg.set("island.compact_priority", cur)
            self.ctx.island.compact._kick() if hasattr(self.ctx.island.compact, "_kick") else self.ctx.island._kick()
            _render_prio()

        def _render_prio():
            while prio_lay.count():
                it = prio_lay.takeAt(0)
                w = it.widget()
                if w is not None:
                    w.setParent(None)
                    w.deleteLater()
            cur = _prio_list()
            for i, p in enumerate(cur):
                row = QtWidgets.QWidget()
                row.setStyleSheet("background:transparent")
                rl = QtWidgets.QHBoxLayout(row)
                rl.setContentsMargins(0, 0, 0, 0)
                rl.setSpacing(6)
                num = QtWidgets.QLabel(f"{i + 1}.")
                num.setFont(ui_font(12, W.Medium, num=True))
                num.setStyleSheet(f"color:{P.text3};background:transparent")
                lbl = QtWidgets.QLabel(prio_map[p])
                lbl.setFont(ui_font(12.5, W.Medium))
                lbl.setStyleSheet(f"color:{P.text1};background:transparent")
                rl.addWidget(num)
                rl.addWidget(lbl)
                rl.addStretch(1)
                up = self._btn("↑")
                down = self._btn("↓")
                ord_qss = (f"QPushButton{{background:{P.seg_bg};color:{P.text1};border:1px solid {P.border};"
                           f"border-radius:8px;padding:0}}"
                           f"QPushButton:hover{{background:{P.hover}}}"
                           f"QPushButton:disabled{{background:{P.seg_bg};color:{P.text3};border:1px solid {P.border}}}")
                up.setFixedSize(32, 30)
                down.setFixedSize(32, 30)
                up.setStyleSheet(ord_qss)
                down.setStyleSheet(ord_qss)
                up.setEnabled(i > 0)
                down.setEnabled(i < len(cur) - 1)
                up.clicked.connect(lambda _=False, idx=i: _move_prio(idx, -1))
                down.clicked.connect(lambda _=False, idx=i: _move_prio(idx, 1))
                rl.addWidget(up)
                rl.addWidget(down)
                prio_lay.addWidget(row)

        _render_prio()

        lay.addWidget(_section_label("收起态轮换与优先级"))
        lay.addWidget(_build_card([
            _setting_row("自动轮播", sw_cycle_auto),
            _setting_row("表情 / 信息轮换间隔", st_cycle),
            _setting_row("默认展示内容", seg_default),
            _setting_row("总是显示表情", sw_always_pet),
            _setting_row("总是显示信息", sw_always_info),
            _setting_row("通知临时覆盖", sw_notice),
            _setting_row("临时覆盖结束后", seg_restore),
        ]))
        prio_card = _card_frame()
        pcl = QtWidgets.QVBoxLayout(prio_card)
        pcl.setContentsMargins(0, 6, 0, 6)
        pcl.setSpacing(0)
        hint = QtWidgets.QLabel("下面越靠前优先级越高（用 ↑ ↓ 调整，自动保存）")
        hint.setFont(ui_font(11.5))
        hint.setStyleSheet(f"color:{P.text2};background:transparent;padding:4px 16px")
        pcl.addWidget(hint)
        pcl.addWidget(prio_box)
        lay.addWidget(prio_card)
        return box

    # ---------------- 位置（参考图三） ----------------
    def _build_position(self) -> QtWidgets.QWidget:
        box = QtWidgets.QWidget()
        lay = QtWidgets.QVBoxLayout(box)
        lay.setContentsMargins(0, 0, 0, 0)
        lay.setSpacing(12)

        cb_screen = QtWidgets.QComboBox()
        cb_screen.setFixedHeight(30)
        cb_screen.setMinimumWidth(220)
        cb_screen.setStyleSheet(f"QComboBox{{background:{P.input};border:1px solid {P.border};border-radius:8px;padding:0 10px;color:{P.text1}}}")
        cb_screen.addItem("跟随主屏", "")
        screens = QtGui.QGuiApplication.screens()
        cur_scr = cfg.get("island.screen_name") or ""
        for idx, s in enumerate(screens):
            g = s.geometry()
            cb_screen.addItem(f"显示器 {idx + 1} · {s.name()} ({g.width()}×{g.height()})", s.name())
        if cur_scr:
            i = cb_screen.findData(cur_scr)
            if i >= 0:
                cb_screen.setCurrentIndex(i)
        cb_screen.currentIndexChanged.connect(
            lambda _: self.ctx.island.set_placement(screen_name=cb_screen.currentData())
        )

        seg_edge = SegGroup([("top", "顶部"), ("bottom", "底部"), ("left", "左侧"), ("right", "右侧")],
                            self.ctx.island.edge)
        seg_edge.changed.connect(lambda e: self.ctx.island.set_placement(edge=e))

        pos_wrap = QtWidgets.QWidget()
        pl = QtWidgets.QHBoxLayout(pos_wrap)
        pl.setContentsMargins(0, 0, 0, 0)
        pl.setSpacing(8)
        b_dec = self._btn("←")
        b_inc = self._btn("→")
        b_center = self._btn("恢复居中")
        b_dec.setFixedWidth(32)
        b_inc.setFixedWidth(32)
        sl = QtWidgets.QSlider(Qt.Orientation.Horizontal)
        sl.setRange(0, 100)
        sl.setValue(round(self.ctx.island.pos_frac * 100))
        sl.setFixedWidth(180)
        sl.valueChanged.connect(lambda v: self.ctx.island.set_placement(pos_frac=v / 100.0))
        b_dec.clicked.connect(lambda: sl.setValue(max(0, sl.value() - 5)))
        b_inc.clicked.connect(lambda: sl.setValue(min(100, sl.value() + 5)))
        b_center.clicked.connect(lambda: sl.setValue(50))
        pl.addWidget(b_dec)
        pl.addWidget(sl)
        pl.addWidget(b_inc)
        pl.addWidget(b_center)

        lay.addWidget(_build_card([
            _setting_row("显示屏", cb_screen),
            _setting_row("停靠边", seg_edge),
            _setting_row("沿边位置", pos_wrap),
        ]))
        return box

    # ---------------- 页面管理（参考图四） ----------------
    def _build_pages(self) -> QtWidgets.QWidget:
        box = QtWidgets.QWidget()
        lay = QtWidgets.QVBoxLayout(box)
        lay.setContentsMargins(0, 0, 0, 0)
        lay.setSpacing(12)

        preview = IslandPreviewBanner()
        lay.addWidget(_section_label("岛上显示"))
        lay.addWidget(_build_card([preview]))

        def island_opt(title: str, key: str, default: bool, sub: str = ""):
            sw = ToggleSwitch(bool(cfg.get(key, default)))

            def on_chg(on):
                cfg.set(key, on)
                if key == "island.show_perf":
                    # 收起态要显示性能时才让 PerfService 按 1 秒推送
                    self.ctx.perf.watching = max(0, self.ctx.perf.watching + (1 if on else -1))
                preview.update()
                self.ctx.island._kick()
            sw.toggled.connect(on_chg)
            return _setting_row(title, sw, sub)

        lay.addWidget(_section_label("收起态常驻组件"))
        lay.addWidget(_build_card([
            island_opt("时间", "island.show_time", True),
            island_opt("天气", "island.show_weather", True),
            island_opt("无线设备电量", "island.show_wireless", True),
            island_opt("电脑电量", "island.show_pc_battery", True),
            island_opt("番茄钟计时", "island.show_pomodoro", True),
            island_opt("性能", "island.show_perf", False),
        ]))

        order_holder = QtWidgets.QWidget()
        order_holder.setStyleSheet("background:transparent")
        order_lay = QtWidgets.QVBoxLayout(order_holder)
        order_lay.setContentsMargins(0, 0, 0, 0)

        def _mini(text: str, tip: str, cb):
            b = QtWidgets.QToolButton()
            b.setText(text)
            b.setToolTip(tip)
            b.setFixedSize(26, 26)
            b.setCursor(Qt.CursorShape.PointingHandCursor)
            b.setStyleSheet(
                "QToolButton{background:transparent;border:1px solid rgba(120,120,120,0.38);"
                f"border-radius:6px;color:{P.text2};font-size:13px}}"
                "QToolButton:hover{background:rgba(120,120,120,0.12)}")
            b.clicked.connect(cb)
            return b

        def _move_page(key: str, delta: int):
            island = self.ctx.island
            order = [k for k in island.page_order() if k != "home"]
            if key not in order:
                return
            i = order.index(key)
            j = i + delta
            if not (0 <= j < len(order)):
                return
            order[i], order[j] = order[j], order[i]
            island.set_page_order(["home"] + order)
            _rebuild_rows()

        def _rebuild_rows():
            while order_lay.count():
                item = order_lay.takeAt(0)
                wdg = item.widget()
                if wdg is not None:
                    wdg.deleteLater()
            island = self.ctx.island
            nav_keys = set(island.nav.keys())
            rows = []
            for key in [k for k in island.page_order() if k != "home"]:
                pg = island.page_by_key.get(key)
                if pg is None:
                    continue
                sw = ToggleSwitch(key in nav_keys)
                sw.toggled.connect(lambda on, k=key: self.cb["set_page_enabled"](k, on))
                box = QtWidgets.QWidget()
                box.setStyleSheet("background:transparent")
                hb = QtWidgets.QHBoxLayout(box)
                hb.setContentsMargins(0, 0, 0, 0)
                hb.setSpacing(6)
                hb.addWidget(_mini("↑", "上移", lambda _=False, k=key: _move_page(k, -1)))
                hb.addWidget(_mini("↓", "下移", lambda _=False, k=key: _move_page(k, 1)))
                hb.addWidget(sw)
                rows.append(_setting_row(pg.title, box))
            order_lay.addWidget(_build_card(rows))

        _rebuild_rows()
        lay.addWidget(_section_label("展开导航页面"))
        lay.addWidget(_section_label("排序（也可以直接右键岛上导航栏 → 调整栏位顺序，拖放调换）"))
        lay.addWidget(order_holder)
        return box

    # ---------------- 独立 Dock 栏设置合集 ----------------
    def _build_dock(self) -> QtWidgets.QWidget:
        box = QtWidgets.QWidget()
        lay = QtWidgets.QVBoxLayout(box)
        lay.setContentsMargins(0, 0, 0, 0)
        lay.setSpacing(12)

        dock = getattr(self.ctx, "dock", None)

        def _rebuild():
            if dock is not None:
                dock.rebuild()

        def _repaint():
            if dock is not None:
                dock._recompute_wave()
                dock.update()

        def _num(key: str, default: int) -> int:
            v = cfg.get(key)
            return default if v is None else int(v)

        sw_dock = ToggleSwitch(bool(cfg.get("dock.enabled", False)))
        if dock is not None:
            sw_dock.toggled.connect(dock.set_enabled)
            if hasattr(dock, "enabled_changed"):
                def _on_dock_sync(on, _sw=sw_dock):
                    import shiboken6
                    if shiboken6.isValid(_sw):
                        _sw.setChecked(on)
                dock.enabled_changed.connect(_on_dock_sync)
        else:
            sw_dock.toggled.connect(lambda on: cfg.set("dock.enabled", on))

        cur_zm = cfg.get("dock.z_mode") or ("top" if cfg.get("dock.always_on_top") else "normal")
        seg_z = SegGroup([("normal", "普通不置顶"), ("bottom", "贴近桌面"), ("top", "始终置顶")], cur_zm)
        seg_z.changed.connect(lambda m: (
            cfg.set("dock.z_mode", m, save=False),
            cfg.set("dock.always_on_top", m == "top"),
            dock.apply_window_mode() if dock else None,
        ))

        sw_autohide = ToggleSwitch(bool(cfg.get("dock.auto_hide", False)))
        sw_autohide.toggled.connect(lambda on: (
            cfg.set("dock.auto_hide", on),
            dock.apply_window_mode() if dock else None,
        ))

        seg_dedge = SegGroup([("bottom", "底部"), ("left", "左侧"), ("right", "右侧")],
                             cfg.get("dock.edge", "bottom"))
        seg_dedge.changed.connect(lambda e: (cfg.set("dock.edge", e), _rebuild()))

        # 沿边位置
        off_wrap = QtWidgets.QWidget()
        ol = QtWidgets.QHBoxLayout(off_wrap)
        ol.setContentsMargins(0, 0, 0, 0)
        ol.setSpacing(8)
        off_val = cfg.get("dock.offset")
        off_sl = QtWidgets.QSlider(Qt.Orientation.Horizontal)
        off_sl.setRange(0, 100)
        off_sl.setValue(round((0.5 if off_val is None else float(off_val)) * 100))
        off_sl.setFixedWidth(180)
        btn_off_center = self._btn("居中")
        off_sl.valueChanged.connect(lambda v: (
            cfg.set("dock.offset", round(v / 100.0, 3)),
            dock._position() if dock else None,
        ))
        btn_off_center.clicked.connect(lambda: off_sl.setValue(50))
        ol.addWidget(off_sl)
        ol.addWidget(btn_off_center)

        st_margin = Stepper(_num("dock.edge_margin", 6), 0, 48, 2, "px")
        st_margin.changed.connect(lambda v: (cfg.set("dock.edge_margin", v), dock._position() if dock else None))

        lay.addWidget(_section_label("开启与窗口层级"))
        lay.addWidget(_build_card([
            _setting_row("启用桌面 Dock 栏", sw_dock),
            _setting_row("窗口层级", seg_z),
            _setting_row("靠近边缘自动隐藏", sw_autohide),
            _setting_row("停靠位置", seg_dedge),
            _setting_row("沿边位置", off_wrap),
            _setting_row("距屏幕边缘间距", st_margin),
        ]))

        # 背景样式与透明度（0%~100% 支持全透明）
        seg_bg = SegGroup([
            ("glass", "毛玻璃"),
            ("solid", "纯色"),
            ("pill", "胶囊"),
            ("shelf", "3D 底托"),
            ("none", "无背景"),
        ], cfg.get("dock.bg_style") or "glass")
        seg_bg.changed.connect(lambda s: (cfg.set("dock.bg_style", s), _rebuild()))

        op_wrap = QtWidgets.QWidget()
        op_l = QtWidgets.QHBoxLayout(op_wrap)
        op_l.setContentsMargins(0, 0, 0, 0)
        op_l.setSpacing(8)
        op_sl = QtWidgets.QSlider(Qt.Orientation.Horizontal)
        op_sl.setRange(0, 100)
        op_sl.setValue(_num("dock.bg_opacity", 72))
        op_sl.setFixedWidth(160)
        op_lbl = QtWidgets.QLabel(f"{op_sl.value()}%")
        op_lbl.setFixedWidth(40)
        op_lbl.setFont(ui_font(12.5, W.Medium, num=True))
        op_lbl.setStyleSheet(f"color:{P.text1}")
        btn_full_t = self._btn("全透明")
        op_sl.valueChanged.connect(lambda v: (
            op_lbl.setText(f"{v}%"),
            cfg.set("dock.bg_opacity", v),
            _repaint(),
        ))
        btn_full_t.clicked.connect(lambda: op_sl.setValue(0))
        op_l.addWidget(op_sl)
        op_l.addWidget(op_lbl)
        op_l.addWidget(btn_full_t)

        st_rad = Stepper(_num("dock.corner_radius", 16), 0, 28, 2, "px")
        st_rad.changed.connect(lambda v: (cfg.set("dock.corner_radius", v), _repaint()))
        sw_border = ToggleSwitch(bool(cfg.get("dock.show_border", True)))
        sw_border.toggled.connect(lambda on: (cfg.set("dock.show_border", on), _repaint()))

        lay.addWidget(_section_label("背景样式与透明度"))
        lay.addWidget(_build_card([
            _setting_row("背景样式", seg_bg),
            _setting_row("背景透明度", op_wrap),
            _setting_row("背景圆角", st_rad),
            _setting_row("显示底板边框高光", sw_border),
        ]))

        # 图标与动画效果
        st_dsize = Stepper(_num("dock.icon_size", 46), 28, 72, 2, "px")
        st_dsize.changed.connect(lambda v: (cfg.set("dock.icon_size", v), _rebuild()))
        st_dgap = Stepper(_num("dock.icon_gap", 14), 4, 28, 2, "px")
        st_dgap.changed.connect(lambda v: (cfg.set("dock.icon_gap", v), _rebuild()))

        zoom_wrap = QtWidgets.QWidget()
        zl = QtWidgets.QHBoxLayout(zoom_wrap)
        zl.setContentsMargins(0, 0, 0, 0)
        zl.setSpacing(8)
        raw_z = cfg.get("dock.zoom_scale")
        zoom_sl = QtWidgets.QSlider(Qt.Orientation.Horizontal)
        zoom_sl.setRange(10, 22)
        zoom_sl.setValue(round((1.72 if raw_z is None else float(raw_z)) * 10))
        zoom_sl.setFixedWidth(150)
        zoom_lbl = QtWidgets.QLabel(f"{zoom_sl.value() / 10:.1f}×")
        zoom_lbl.setFixedWidth(40)
        zoom_lbl.setFont(ui_font(12.5, W.Medium, num=True))
        zoom_lbl.setStyleSheet(f"color:{P.text1}")
        btn_z_off = self._btn("不放大")
        zoom_sl.valueChanged.connect(lambda v: (
            zoom_lbl.setText(f"{v / 10:.1f}×"),
            cfg.set("dock.zoom_scale", round(v / 10.0, 2)),
            _rebuild(),
        ))
        btn_z_off.clicked.connect(lambda: zoom_sl.setValue(10))
        zl.addWidget(zoom_sl)
        zl.addWidget(zoom_lbl)
        zl.addWidget(btn_z_off)

        sw_refl = ToggleSwitch(bool(cfg.get("dock.show_reflection", True)))
        sw_refl.toggled.connect(lambda on: (cfg.set("dock.show_reflection", on), _rebuild()))
        sw_lbl = ToggleSwitch(bool(cfg.get("dock.hover_label", True)))
        sw_lbl.toggled.connect(lambda on: (cfg.set("dock.hover_label", on), _repaint()))
        sw_dot = ToggleSwitch(bool(cfg.get("dock.show_running_dot", True)))
        sw_dot.toggled.connect(lambda on: (cfg.set("dock.show_running_dot", on),
                                           dock._poll_running() if dock else None))

        lay.addWidget(_section_label("图标与动画"))
        lay.addWidget(_build_card([
            _setting_row("图标大小", st_dsize),
            _setting_row("图标间距", st_dgap),
            _setting_row("悬停放大倍数", zoom_wrap),
            _setting_row("图标镜像倒影", sw_refl),
            _setting_row("悬停名称气泡", sw_lbl),
            _setting_row("已运行应用指示点", sw_dot),
        ]))

        # 图标内容管理（与从 Dock 拖出隐藏同步）
        item_switches: dict[str, ToggleSwitch] = {}

        def dock_item_opt(key: str, title: str, sub: str = ""):
            items = dict(cfg.get("dock.items") or {})
            sw = ToggleSwitch(bool(items.get(key, True)))
            item_switches[key] = sw

            def on_chg(on):
                cur = dict(cfg.get("dock.items") or {})
                cur[key] = on
                cfg.set("dock.items", cur)
                _rebuild()
            sw.toggled.connect(on_chg)
            return _setting_row(title, sw, sub)

        if dock is not None and hasattr(dock, "items_changed"):
            def _sync_items():
                import shiboken6
                cur = dict(cfg.get("dock.items") or {})
                for k, sw in item_switches.items():
                    if shiboken6.isValid(sw):
                        sw.setChecked(bool(cur.get(k, True)))
            dock.items_changed.connect(_sync_items)

        sw_apps = ToggleSwitch(bool(cfg.get("dock.show_apps", True)))
        sw_apps.toggled.connect(lambda on: (cfg.set("dock.show_apps", on), _rebuild()))
        btn_manage = self._btn("打开快速启动管理…")
        btn_manage.clicked.connect(lambda: (self.ctx.island.expand("launch"), self.ctx.island.raise_()))

        lay.addWidget(_section_label("Dock 图标与系统快捷方式"))
        lay.addWidget(_build_card([
            dock_item_opt("start", "开始菜单"),
            dock_item_opt("recycle", "回收站"),
            dock_item_opt("explorer", "资源管理器"),
            dock_item_opt("control", "控制面板"),
            _setting_row("显示快速启动应用", sw_apps),
            _setting_row("快速启动列表", btn_manage),
        ]))

        btn_dock_export = self._btn("导出布局")
        btn_dock_import = self._btn("导入布局")
        btn_dock_restore = self._btn("恢复上次布局")
        btn_dock_export.clicked.connect(self.export_dock_layout)
        btn_dock_import.clicked.connect(self.import_dock_layout)
        btn_dock_restore.clicked.connect(self.restore_dock_layout)
        dock_act = QtWidgets.QWidget()
        dal = QtWidgets.QHBoxLayout(dock_act)
        dal.setContentsMargins(0, 0, 0, 0)
        dal.setSpacing(8)
        dal.addWidget(btn_dock_export)
        dal.addWidget(btn_dock_import)
        dal.addWidget(btn_dock_restore)
        dal.addStretch(1)
        lay.addWidget(_section_label("Dock 布局备份与分享"))
        lay.addWidget(_build_card([
            _setting_row("导入 / 导出 / 恢复", dock_act),
        ]))
        return box

    def _dock_layout_refresh(self):
        dock = getattr(self.ctx, "dock", None)
        if dock is not None:
            try:
                dock.rebuild()
            except Exception:  # noqa: BLE001
                pass
            try:
                dock.apply_window_mode()
            except Exception:  # noqa: BLE001
                pass

    def export_dock_layout(self):
        from ..core.docklayout import export_layout
        ans = QtWidgets.QMessageBox.question(
            self, "导出 Dock 布局",
            "是否在布局文件中包含本地应用的绝对路径？\n\n"
            "否（推荐）：不含路径，适合分享给其他电脑；\n是：仅用于自己备份，会包含本机路径。",
            QtWidgets.QMessageBox.StandardButton.Yes | QtWidgets.QMessageBox.StandardButton.No,
            QtWidgets.QMessageBox.StandardButton.No)
        include_paths = ans == QtWidgets.QMessageBox.StandardButton.Yes
        p, _ = QtWidgets.QFileDialog.getSaveFileName(
            self, "导出 Dock 布局", os.path.join(os.path.expanduser("~"), "wisland-dock-layout.json"),
            "Dock 布局 (*.json)")
        if not p:
            return
        try:
            data = export_layout(include_paths=include_paths)
            import json
            with open(p, "w", encoding="utf-8") as f:
                json.dump(data, f, ensure_ascii=False, indent=2)
            QtWidgets.QMessageBox.information(self, "导出成功", f"Dock 布局已导出至：\n{p}")
        except Exception as e:  # noqa: BLE001
            QtWidgets.QMessageBox.warning(self, "导出失败", str(e))

    def import_dock_layout(self):
        from ..core.docklayout import import_layout
        p, _ = QtWidgets.QFileDialog.getOpenFileName(
            self, "导入 Dock 布局", "", "Dock 布局 (*.json)")
        if not p:
            return
        try:
            ok, msg = import_layout(p)
        except Exception as e:  # noqa: BLE001
            ok, msg = False, str(e)
        if not ok:
            QtWidgets.QMessageBox.warning(self, "导入失败", f"布局文件无效，当前配置未改动：\n{msg}")
            return
        self._dock_layout_refresh()
        QtWidgets.QMessageBox.information(self, "导入成功", msg or "Dock 布局已应用。")

    def restore_dock_layout(self):
        from ..core.docklayout import restore_backup
        try:
            ok, msg = restore_backup()
        except Exception as e:  # noqa: BLE001
            ok, msg = False, str(e)
        if not ok:
            QtWidgets.QMessageBox.information(self, "恢复布局", msg or "还没有导入过的布局备份。")
            return
        self._dock_layout_refresh()
        QtWidgets.QMessageBox.information(self, "已恢复", msg or "已恢复上一次导入前的 Dock 布局。")

    # ---------------- 专注与健康（参考图五） ----------------
    def _build_preset_editor(self) -> QtWidgets.QWidget:
        card = _card_frame()
        outer = QtWidgets.QVBoxLayout(card)
        outer.setContentsMargins(14, 12, 14, 12)
        outer.setSpacing(10)

        self._preset_grid = QtWidgets.QGridLayout()
        self._preset_grid.setHorizontalSpacing(10)
        self._preset_grid.setVerticalSpacing(8)
        outer.addLayout(self._preset_grid)

        bottom = QtWidgets.QHBoxLayout()
        bottom.setContentsMargins(0, 0, 0, 0)
        bottom.setSpacing(10)
        self._preset_add_btn = PillButton("添加预设", G.ADD, height=28)
        self._preset_add_btn.clicked.connect(self._add_preset)
        self._preset_hint = QtWidgets.QLabel("最多 6 组；运行中的番茄钟会在下一阶段使用新时长")
        self._preset_hint.setFont(ui_font(11))
        self._preset_hint.setStyleSheet(f"color:{P.text3};background:transparent")
        bottom.addWidget(self._preset_add_btn)
        bottom.addWidget(self._preset_hint, 1)
        outer.addLayout(bottom)

        self._rebuild_preset_editor()
        self.ctx.focus.changed.connect(self._on_focus_service_changed)
        return card

    def _preset_signature(self, presets: list[dict]) -> tuple:
        return tuple(
            (str(p.get("name", "")), int(p.get("focus", 0)), int(p.get("break", 0)))
            for p in presets
        )

    def _rebuild_preset_editor(self):
        while self._preset_grid.count():
            item = self._preset_grid.takeAt(0)
            w = item.widget()
            if w is not None:
                w.deleteLater()
        self._preset_rows = []
        self._preset_ui_state = None
        presets = self.ctx.focus.presets()
        self._preset_sig = self._preset_signature(presets)

        headers = ("预设名称", "专注", "休息", "", "")
        for col, text in enumerate(headers):
            lbl = QtWidgets.QLabel(text)
            lbl.setFont(ui_font(11, W.Medium))
            lbl.setStyleSheet(f"color:{P.text3};background:transparent")
            self._preset_grid.addWidget(lbl, 0, col)

        for i, p in enumerate(presets):
            name = QtWidgets.QLineEdit(str(p.get("name") or f"预设 {i + 1}"))
            name.setMaxLength(12)
            name.setFixedHeight(30)
            name.setPlaceholderText(f"预设 {i + 1}")
            name.setStyleSheet(
                f"QLineEdit{{background:{P.seg_bg};border:1px solid {P.border};border-radius:8px;"
                f"color:{P.text1};padding:0 10px;font-size:12.5px}}"
            )
            focus = Stepper(int(p.get("focus", 25)), 1, 180, 5, "分")
            brk = Stepper(int(p.get("break", 5)), 1, 60, 1, "分")
            use = PillButton("使用", height=28)
            delete = IconButton(G.TRASH, 28, 12, "删除这组预设")

            name.editingFinished.connect(self._save_preset_editor)
            focus.changed.connect(lambda _v, idx=i: self._save_preset_editor(idx))
            brk.changed.connect(lambda _v, idx=i: self._save_preset_editor(idx))
            use.clicked.connect(lambda _checked=False, idx=i: self._select_preset(idx))
            delete.clicked.connect(lambda _checked=False, idx=i: self._delete_preset(idx))

            self._preset_grid.addWidget(name, i + 1, 0)
            self._preset_grid.addWidget(focus, i + 1, 1)
            self._preset_grid.addWidget(brk, i + 1, 2)
            self._preset_grid.addWidget(use, i + 1, 3)
            self._preset_grid.addWidget(delete, i + 1, 4)
            self._preset_rows.append({
                "name": name, "focus": focus, "break": brk, "use": use, "delete": delete,
            })

        self._preset_grid.setColumnStretch(0, 1)
        self._refresh_preset_editor_state()

    def _collect_preset_editor(self) -> list[dict]:
        out = []
        for i, row in enumerate(getattr(self, "_preset_rows", [])):
            name = row["name"].text().strip() or f"预设 {i + 1}"
            out.append({
                "name": name[:12],
                "focus": int(row["focus"].value),
                "break": int(row["break"].value),
            })
        return out

    def _refresh_preset_editor_state(self):
        rows = getattr(self, "_preset_rows", [])
        active = self.ctx.focus.active_preset_index()
        add_enabled = len(rows) < self.ctx.focus.MAX_PRESETS
        state = (
            len(rows),
            tuple(i == active for i in range(len(rows))),
            tuple(len(rows) > 1 for _ in rows),
            add_enabled,
        )
        if getattr(self, "_preset_ui_state", None) == state:
            return
        self._preset_ui_state = state
        for i, row in enumerate(rows):
            is_active = i == active
            row["use"].set_text("使用中" if is_active else "使用")
            row["use"].primary = is_active
            row["use"].setEnabled(not is_active)
            row["delete"].setEnabled(len(rows) > 1)
        if hasattr(self, "_preset_add_btn"):
            self._preset_add_btn.setEnabled(add_enabled)
        if hasattr(self, "_preset_hint"):
            self._preset_hint.setText(
                f"已设置 {len(rows)}/{self.ctx.focus.MAX_PRESETS} 组；运行中的番茄钟会在下一阶段使用新时长"
            )

    def _save_preset_editor(self, active: int | None = None):
        if not hasattr(self, "_preset_rows"):
            return
        presets = self._collect_preset_editor()
        if active is None:
            active = self.ctx.focus.active_preset_index()
        self.ctx.focus.save_presets(presets, active)
        self._refresh_preset_editor_state()

    def _select_preset(self, index: int):
        self._save_preset_editor(index)

    def _add_preset(self):
        presets = self._collect_preset_editor()
        if len(presets) >= self.ctx.focus.MAX_PRESETS:
            return
        presets.append({"name": f"预设 {len(presets) + 1}", "focus": 25, "break": 5})
        self.ctx.focus.save_presets(presets, self.ctx.focus.active_preset_index())
        self._rebuild_preset_editor()
        if self._preset_rows:
            name = self._preset_rows[-1]["name"]
            QtCore.QTimer.singleShot(0, lambda: (name.setFocus(), name.selectAll()))

    def _delete_preset(self, index: int):
        presets = self._collect_preset_editor()
        if len(presets) <= 1:
            return
        active = self.ctx.focus.active_preset_index()
        if index == active:
            active = max(0, index - 1)
        elif index < active:
            active -= 1
        presets.pop(index)
        self.ctx.focus.save_presets(presets, active)
        self._rebuild_preset_editor()

    def _sync_active_preset_editor(self):
        if not hasattr(self, "_preset_rows"):
            return
        idx = self.ctx.focus.active_preset_index()
        if idx >= len(self._preset_rows):
            return
        row = self._preset_rows[idx]
        row["focus"].value = int(cfg.get("focus.focus_min") or 25)
        row["focus"]._update_text()
        row["break"].value = int(cfg.get("focus.break_min") or 5)
        row["break"]._update_text()

    def _on_focus_service_changed(self, data: dict):
        if not hasattr(self, "_preset_rows"):
            return
        presets = (data or {}).get("presets")
        if not presets:
            self._refresh_preset_editor_state()
            return
        sig = self._preset_signature(presets)
        if sig != getattr(self, "_preset_sig", None):
            self._rebuild_preset_editor()
        else:
            self._refresh_preset_editor_state()

    def _build_focus(self) -> QtWidgets.QWidget:
        box = QtWidgets.QWidget()
        lay = QtWidgets.QVBoxLayout(box)
        lay.setContentsMargins(0, 0, 0, 0)
        lay.setSpacing(12)

        btn_open_focus = self._btn("打开专注页")
        btn_open_focus.clicked.connect(lambda: (self.ctx.island.expand("focus"), self.ctx.island.raise_()))

        st_focus = Stepper(int(cfg.get("focus.focus_min") or 25), 5, 180, 5, "分钟")
        st_focus.changed.connect(lambda v: (
            cfg.set("focus.focus_min", v),
            self.ctx.focus.sync_active_preset(),
            self.ctx.focus.reload_durations(),
            self._sync_active_preset_editor(),
        ))
        st_break = Stepper(int(cfg.get("focus.break_min") or 5), 1, 60, 1, "分钟")
        st_break.changed.connect(lambda v: (
            cfg.set("focus.break_min", v),
            self.ctx.focus.sync_active_preset(),
            self.ctx.focus.reload_durations(),
            self._sync_active_preset_editor(),
        ))
        sw_sound = ToggleSwitch(bool(cfg.get("focus.sound", True)))
        sw_sound.toggled.connect(lambda on: cfg.set("focus.sound", on))

        lay.addWidget(_section_label("番茄钟"))
        sw_f_dnd = ToggleSwitch(bool(cfg.get("focus.dnd", True)))
        sw_f_dnd.toggled.connect(lambda on: (cfg.set("focus.dnd", on), self.ctx.focus._emit()))
        sw_f_link = ToggleSwitch(bool(cfg.get("focus.link_todo", True)))
        sw_f_link.toggled.connect(lambda on: (cfg.set("focus.link_todo", on), self.ctx.focus._emit()))
        lay.addWidget(_build_card([
            _setting_row("专注模式", btn_open_focus),
            _setting_row("专注时长", st_focus),
            _setting_row("休息时长", st_break),
            _setting_row("阶段结束提示音", sw_sound),
            _setting_row("专注期间自动免打扰", sw_f_dnd),
            _setting_row("待办与专注联动", sw_f_link),
        ]))

        lay.addWidget(_section_label("时长预设（最多 6 组）"))
        lay.addWidget(self._build_preset_editor())

        sw_water = ToggleSwitch(bool(cfg.get("health.water_enabled", True)))
        sw_water.toggled.connect(lambda on: (cfg.set("health.water_enabled", on),
                                             self.ctx.focus.refresh_health()))
        st_w_iv = Stepper(int(cfg.get("health.water_interval_min") or 45), 10, 180, 5, "分钟")
        st_w_iv.changed.connect(lambda v: cfg.set("health.water_interval_min", v))
        st_w_cup = Stepper(int(cfg.get("health.water_cup_ml") or 250), 50, 1000, 50, "ml")
        st_w_cup.changed.connect(lambda v: (cfg.set("health.water_cup_ml", v), self.ctx.focus._emit()))
        st_w_goal = Stepper(int(cfg.get("health.water_goal_ml") or 2000), 500, 5000, 250, "ml")
        st_w_goal.changed.connect(lambda v: (cfg.set("health.water_goal_ml", v), self.ctx.focus._emit()))

        sw_sit = ToggleSwitch(bool(cfg.get("health.sit_enabled", True)))
        sw_sit.toggled.connect(lambda on: (cfg.set("health.sit_enabled", on),
                                            self.ctx.focus.refresh_health()))
        st_sit = Stepper(int(cfg.get("health.sit_interval_min") or 60), 15, 180, 5, "分钟")
        st_sit.changed.connect(lambda v: (cfg.set("health.sit_interval_min", v), self.ctx.focus._emit()))

        # 提醒时段
        rng_w = QtWidgets.QWidget()
        rl = QtWidgets.QHBoxLayout(rng_w)
        rl.setContentsMargins(0, 0, 0, 0)
        rl.setSpacing(6)
        st_sh = Stepper(int(cfg.get("health.start_hour") or 9), 0, 23, 1, "时")
        st_eh = Stepper(int(cfg.get("health.end_hour") or 22), 0, 23, 1, "时")
        st_sh.changed.connect(lambda v: cfg.set("health.start_hour", v))
        st_eh.changed.connect(lambda v: cfg.set("health.end_hour", v))
        rl.addWidget(st_sh)
        rl.addWidget(QtWidgets.QLabel("至"))
        rl.addWidget(st_eh)

        sw_lunch = ToggleSwitch(bool(cfg.get("health.lunch_quiet", True)))
        sw_lunch.toggled.connect(lambda on: cfg.set("health.lunch_quiet", on))
        lunch_w = QtWidgets.QWidget()
        ll = QtWidgets.QHBoxLayout(lunch_w)
        ll.setContentsMargins(0, 0, 0, 0)
        ll.setSpacing(6)
        ed_ls = self._line_input(cfg.get("health.lunch_start", "12:00"), "12:00", width=80)
        ed_le = self._line_input(cfg.get("health.lunch_end", "13:30"), "13:30", width=80)
        ed_ls.editingFinished.connect(lambda: cfg.set("health.lunch_start", ed_ls.text().strip()))
        ed_le.editingFinished.connect(lambda: cfg.set("health.lunch_end", ed_le.text().strip()))
        ll.addWidget(ed_ls)
        ll.addWidget(QtWidgets.QLabel("至"))
        ll.addWidget(ed_le)

        lay.addWidget(_section_label("健康提醒"))
        lay.addWidget(_build_card([
            _setting_row("喝水提醒", sw_water),
            _setting_row("提醒间隔", st_w_iv),
            _setting_row("每次记录", st_w_cup),
            _setting_row("每日目标", st_w_goal),
            _setting_row("久坐提醒", sw_sit),
            _setting_row("久坐时长", st_sit),
            _setting_row("提醒时段", rng_w),
            _setting_row("午休不提醒", sw_lunch),
            _setting_row("午休时间", lunch_w),
        ]))
        return box

    # ---------------- 无线设备 ----------------
    def _build_wireless(self) -> QtWidgets.QWidget:
        box = QtWidgets.QWidget()
        lay = QtWidgets.QVBoxLayout(box)
        lay.setContentsMargins(0, 0, 0, 0)
        lay.setSpacing(12)

        dev_list_wrap = QtWidgets.QWidget()
        dev_lay = QtWidgets.QVBoxLayout(dev_list_wrap)
        dev_lay.setContentsMargins(16, 12, 16, 12)
        dev_lay.setSpacing(8)

        def render_devices(state: dict):
            import shiboken6
            if not shiboken6.isValid(dev_list_wrap) or not shiboken6.isValid(dev_lay):
                return
            while dev_lay.count():
                it = dev_lay.takeAt(0)
                if it.widget():
                    it.widget().deleteLater()
            devs = state.get("devices") or []
            pc = state.get("pc") or {}
            if pc.get("present"):
                lbl = QtWidgets.QLabel(f"本机电池：{pc.get('pct', 0)}%" + ("（充电中）" if pc.get("charging") else ""))
                lbl.setFont(ui_font(13, W.Medium))
                dev_lay.addWidget(lbl)
            if not devs:
                empty = QtWidgets.QLabel("暂未检测到支持电量上报的设备（蓝牙耳机请确认已在蓝牙模式下连接，鼠标/键盘请先唤醒）")
                empty.setFont(ui_font(12.5))
                empty.setStyleSheet(f"color:{P.text2}")
                dev_lay.addWidget(empty)
            else:
                aliases = {str(k): str(v) for k, v in (cfg.get("wireless.aliases") or {}).items()}
                hidden = {str(x).casefold() for x in (cfg.get("wireless.hidden") or [])}
                for d in devs:
                    addr = (d.get("addr") or "").strip()
                    raw = (addr or d.get("name") or "").strip()
                    row = QtWidgets.QWidget()
                    row.setStyleSheet("background:transparent")
                    rl = QtWidgets.QHBoxLayout(row)
                    rl.setContentsMargins(0, 2, 0, 2)
                    rl.setSpacing(8)
                    ed = self._line_input(aliases.get(addr) or d.get("name", ""), "设备别名", width=200)
                    ed.setToolTip("为设备设置自定义显示名")

                    def save_alias(k=addr, _ed=ed):
                        val = _ed.text().strip()
                        aliases = dict(cfg.get("wireless.aliases") or {})
                        if val:
                            aliases[k or d.get("name", "")] = val
                        else:
                            aliases.pop(k or d.get("name", ""), None)
                        cfg.set("wireless.aliases", aliases)
                    ed.editingFinished.connect(save_alias)
                    suffix = "（休眠）" if d.get("asleep") else ("（充电中）" if d.get("charging") else "")
                    pct = QtWidgets.QLabel(f"{d.get('pct', 0)}%{suffix}")
                    pct.setFont(ui_font(13, W.DemiBold, num=True))
                    pct.setStyleSheet(f"color:{P.text1}")
                    sw_hide = ToggleSwitch(raw.casefold() in hidden)
                    sw_hide.setToolTip("隐藏该设备")

                    def toggle_hide(on, k=raw):
                        lst = [str(x) for x in (cfg.get("wireless.hidden") or [])]
                        if on:
                            if k not in lst:
                                lst.append(k)
                        else:
                            lst = [x for x in lst if x != k]
                        cfg.set("wireless.hidden", lst)
                        self.ctx.wireless.refresh()
                    sw_hide.toggled.connect(toggle_hide)
                    rl.addWidget(ed, 1)
                    kind_txt = {"headset": "耳机", "mouse": "鼠标", "keyboard": "键盘", "gamepad": "手柄"}.get(
                        str(d.get("kind") or ""), "设备")
                    ktag = QtWidgets.QLabel(kind_txt)
                    ktag.setFont(ui_font(11))
                    ktag.setStyleSheet(f"color:{P.text2}")
                    rl.addWidget(ktag)
                    rl.addWidget(pct)
                    rl.addWidget(QtWidgets.QLabel("隐藏"))
                    rl.addWidget(sw_hide)
                    dev_lay.addWidget(row)
            hidden_list = [str(x) for x in (cfg.get("wireless.hidden") or []) if str(x).strip()]
            if hidden_list:
                hrow = QtWidgets.QWidget()
                hrow.setStyleSheet("background:transparent")
                hl = QtWidgets.QHBoxLayout(hrow)
                hl.setContentsMargins(0, 6, 0, 0)
                hl.setSpacing(8)
                hlbl = QtWidgets.QLabel(f"已隐藏 {len(hidden_list)} 个设备（{', '.join(hidden_list[:3])}{'…' if len(hidden_list) > 3 else ''}）")
                hlbl.setFont(ui_font(11.5))
                hlbl.setStyleSheet(f"color:{P.text2}")
                btn_unhide = self._btn("恢复显示")
                btn_unhide.clicked.connect(lambda: (cfg.set("wireless.hidden", []), self.ctx.wireless.refresh(), _rebuild_devs()))
                hl.addWidget(hlbl, 1)
                hl.addWidget(btn_unhide)
                dev_lay.addWidget(hrow)

        def _on_wireless_update(state: dict):
            import shiboken6
            if not shiboken6.isValid(dev_list_wrap):
                try:
                    self.ctx.wireless.updated.disconnect(_on_wireless_update)
                except (RuntimeError, TypeError):
                    pass
                return
            render_devices(state)

        render_devices(self.ctx.wireless.state)
        self.ctx.wireless.updated.connect(_on_wireless_update)
        def _disconnect_wireless(*_):
            sig = getattr(self.ctx.wireless, "updated", None)
            if sig is not None and hasattr(sig, "disconnect"):
                try:
                    sig.disconnect(_on_wireless_update)
                except (RuntimeError, TypeError):
                    pass

        dev_list_wrap.destroyed.connect(_disconnect_wireless)

        btn_scan = self._btn("立即扫描", primary=True)
        btn_scan.clicked.connect(self.ctx.wireless.refresh)

        sw_low = ToggleSwitch(bool(cfg.get("wireless.low_alert", True)))
        sw_low.toggled.connect(lambda on: cfg.set("wireless.low_alert", on))
        st_low = Stepper(int(cfg.get("wireless.low_pct") or 20), 5, 50, 5, "%")
        st_low.changed.connect(lambda v: cfg.set("wireless.low_pct", v))
        st_iv = Stepper(int(cfg.get("wireless.interval_s") or 15), 5, 120, 5, "秒")
        st_iv.changed.connect(lambda v: cfg.set("wireless.interval_s", v))

        sw_first = ToggleSwitch(bool(cfg.get("island.wireless_headset_first", True)))

        def _on_first(on):
            cfg.set("island.wireless_headset_first", on)
            self.ctx.island._kick()

        sw_first.toggled.connect(_on_first)
        st_cnt = Stepper(int(cfg.get("island.wireless_count") or 3), 1, 3, 1, "台")
        st_cnt.changed.connect(lambda v: (cfg.set("island.wireless_count", v), self.ctx.island._kick()))

        lay.addWidget(_section_label("当前设备"))
        lay.addWidget(_build_card([
            _setting_row("设备电量扫描", btn_scan),
            dev_list_wrap,
        ]))
        lay.addWidget(_section_label("电量提醒与轮询"))
        lay.addWidget(_build_card([
            _setting_row("低电量弹窗提醒", sw_low),
            _setting_row("低电量阈值", st_low),
            _setting_row("检测间隔", st_iv),
        ]))
        return box

    # ---------------- 性能 ----------------
    def _build_camera(self) -> QtWidgets.QWidget:
        from ..services.camera_monitor import state_text, ui_app_name, STATE_IN_USE, STATE_UNAVAILABLE, STATE_UNKNOWN
        import time as _t

        box = QtWidgets.QWidget()
        lay = QtWidgets.QVBoxLayout(box)
        lay.setContentsMargins(0, 0, 0, 0)
        lay.setSpacing(12)
        cam = getattr(self.ctx, "camera", None)

        def push():
            if cam is not None and hasattr(cam, "reapply"):
                cam.reapply()

        def make_sw(key: str, default: bool, after=None):
            sw = ToggleSwitch(bool(cfg.get(key, default)))
            def _on(on):
                cfg.set(key, bool(on))
                if after is not None:
                    after()
                push()
            sw.toggled.connect(_on)
            return sw

        sw_enabled = make_sw("camera.enabled", True)
        sw_compact = make_sw("camera.show_in_compact", True)
        sw_notify = make_sw("camera.notify_on_start", True)
        lay.addWidget(_section_label("摄像头使用提醒"))
        lay.addWidget(_build_card([
            _setting_row("摄像头使用提醒总开关", sw_enabled),
            _setting_row("收起态显示摄像头活动", sw_compact, "使用期间持续显示标识，直到确认摄像头停止使用"),
            _setting_row("开始使用时弹出通知", sw_notify),
        ]))

        lbl_state = QtWidgets.QLabel("")
        lbl_state.setWordWrap(True)
        lbl_state.setFont(ui_font(13, W.DemiBold))
        lbl_state.setTextInteractionFlags(Qt.TextInteractionFlag.TextSelectableByMouse)
        lbl_check = QtWidgets.QLabel("")
        lbl_check.setWordWrap(True)
        lbl_check.setFont(ui_font(11.5))
        lbl_check.setStyleSheet(f"color:{P.text2};background:transparent")
        lbl_cap = QtWidgets.QLabel("")
        lbl_cap.setWordWrap(True)
        lbl_cap.setFont(ui_font(11.5))
        lbl_cap.setStyleSheet(f"color:{P.text3};background:transparent")
        btn_now = self._btn("立即检测")

        status_rows = [lbl_state]
        status_wrap = QtWidgets.QWidget()
        status_wrap.setStyleSheet("background:transparent")
        sl = QtWidgets.QVBoxLayout(status_wrap)
        sl.setContentsMargins(16, 12, 16, 12)
        sl.setSpacing(6)
        for w in status_rows:
            sl.addWidget(w)
        row_now = QtWidgets.QWidget()
        rl = QtWidgets.QHBoxLayout(row_now)
        rl.setContentsMargins(0, 0, 0, 0)
        rl.addWidget(btn_now)
        rl.addStretch(1)
        sl.addWidget(row_now)
        lay.addWidget(_section_label("检测状态（与提醒开关分离）"))
        lay.addWidget(_build_card([status_wrap]))

        def refresh():
            if cam is None:
                d = {"state": STATE_UNAVAILABLE, "supported": False, "reason": "摄像头服务未启动", "last_check": 0}
            elif hasattr(cam, "snapshot"):
                d = cam.snapshot()
            else:
                d = {}
            st = d.get("state")
            lbl_state.setText("当前状态：" + state_text(d, with_app=False))
            if st == STATE_IN_USE:
                lbl_state.setStyleSheet(f"color:{P.danger};background:transparent")
            elif st == "unused":
                lbl_state.setStyleSheet(f"color:{P.ok};background:transparent")
            else:
                lbl_state.setStyleSheet(f"color:{P.warn};background:transparent")
            lc = d.get("last_check") or 0
            last_txt = _t.strftime("%H:%M:%S", _t.localtime(lc)) if lc else "—"
            wm = d.get("watch_mode") or "未启动"
            run_txt = "监控中" if (cam is not None and d.get("supported")) else "未运行"
            line = f"最近检测：{last_txt} · 更新方式：{wm} · {run_txt}"
            if d.get("last_change"):
                line += " · 最近变化：" + _t.strftime("%H:%M:%S", _t.localtime(d.get("last_change")))
            if not bool(cfg.get("camera.enabled", True)):
                line += " · 提醒开关已关闭（检测仍继续）"
            lbl_check.setText(line)
            if not d.get("supported"):
                lbl_cap.setText(
                    "检测能力限制：当前 Windows 环境未提供可读取的摄像头使用记录（ConsentStore\\webcam），"
                    "无法可靠检测摄像头开关；状态会明确显示为“检测不可用”，不会伪造成“未使用”。")
            else:
                lbl_cap.setText(
                    "检测方式：只读 Windows 摄像头隐私记录（LastUsedTimeStart / Stop），不打开摄像头、不采集或保存画面、不录制、不上传。"
                    "兼容性：Windows 11 / 较新的 Windows 10 提供该记录；USB 与内置摄像头均由系统统一记录。"
                    "应用身份来自系统记录（打包应用为包标识，非打包应用为 exe 名称）；无法可靠获取时只显示通用文案。"
                    "若注册表变更通知不可用会退回每 1.5 秒轻量轮询。")

        def do_now():
            if cam is not None and hasattr(cam, "refresh_now"):
                cam.refresh_now()
            refresh()

        btn_now.clicked.connect(do_now)
        if cam is not None and hasattr(cam, "changed"):
            cam.changed.connect(lambda *_: refresh())
        refresh()

        timer = QtCore.QTimer(box)
        timer.timeout.connect(lambda: refresh() if box.isVisible() else None)
        timer.start(1500)

        tip = QtWidgets.QLabel("隐私说明：提醒只基于系统使用记录做本地展示；关闭总开关不会停止检测状态更新。")
        tip.setWordWrap(True)
        tip.setFont(ui_font(11.5))
        tip.setStyleSheet(f"color:{P.text3};background:transparent;padding:2px 4px")
        lay.addWidget(tip)
        lay.addStretch(1)
        return box

    def _build_perf(self) -> QtWidgets.QWidget:
        from .pages import perf as perf_page

        box = QtWidgets.QWidget()
        lay = QtWidgets.QVBoxLayout(box)
        lay.setContentsMargins(0, 0, 0, 0)
        lay.setSpacing(12)

        lay.addWidget(_section_label("性能页显示项目"))
        groups = [("cpu", "CPU 一块"), ("gpu", "显卡 一块"), ("net", "网络与磁盘 一块"), ("all", "曲线")]
        for gkey, title in groups:
            items = [it for it in perf_page.ITEMS if it[1] == gkey]
            if not items:
                continue
            cap = QtWidgets.QLabel(title)
            cap.setFont(ui_font(11, W.Medium))
            cap.setStyleSheet(f"color:{P.text3};background:transparent;padding:6px 4px 0 4px")
            lay.addWidget(cap)
            rows: list[QtWidgets.QWidget] = []
            for key, card, name, default in items:
                sw = ToggleSwitch(bool(cfg.get(key, default)))
                sw.toggled.connect(lambda on, k=key: self._perf_item_changed(k, on))
                rows.append(_setting_row(name, sw))
            lay.addWidget(_build_card(rows))

        lay.addStretch(1)
        return box

    def _perf_item_changed(self, key: str, on: bool):
        from .pages import perf as perf_page

        cfg.set(key, on)
        isl = getattr(self.ctx, "island", None)
        if isl is None:
            return
        pg = getattr(isl, "page_by_key", {}).get("perf")
        if pg is None:
            return
        inner = getattr(pg, "inner", None)
        if inner is not None:
            inner.refresh_items()
        pg.set_height(perf_page.height_for_config())
        isl.page_size_changed()

    # ---------------- 音乐与消息 ----------------
    def _build_media_msg(self) -> QtWidgets.QWidget:
        box = QtWidgets.QWidget()
        lay = QtWidgets.QVBoxLayout(box)
        lay.setContentsMargins(0, 0, 0, 0)
        lay.setSpacing(12)

        sw_auto = ToggleSwitch(bool(cfg.get("media.auto_show", True)))
        sw_auto.toggled.connect(lambda on: cfg.set("media.auto_show", on))
        sw_lyr = ToggleSwitch(bool(cfg.get("media.lyrics", True)))
        sw_lyr.toggled.connect(lambda on: cfg.set("media.lyrics", on))
        seg_lyr = SegGroup(
            [("orig", "仅原文"), ("both", "原文 + 翻译"), ("trans", "仅翻译")],
            cfg.get("media.lyrics_mode", "orig") or "orig",
        )
        seg_lyr.changed.connect(lambda m: (cfg.set("media.lyrics_mode", m), self.ctx.island._kick()))
        sw_ne = ToggleSwitch(bool(cfg.get("media.netease_log", True)))
        sw_ne.toggled.connect(lambda on: cfg.set("media.netease_log", on))

        lay.addWidget(_section_label("媒体与歌词"))
        lay.addWidget(_build_card([
            _setting_row("播放时自动切到音乐视图", sw_auto),
            _setting_row("收起态显示滚动歌词", sw_lyr),
            _setting_row("歌词显示模式", seg_lyr),
        ]))

        def path_picker(key: str, placeholder: str):
            wrap = QtWidgets.QWidget()
            hl = QtWidgets.QHBoxLayout(wrap)
            hl.setContentsMargins(0, 0, 0, 0)
            hl.setSpacing(6)
            ed = self._line_input(cfg.get(key, ""), placeholder, width=220)
            ed.editingFinished.connect(lambda: cfg.set(key, ed.text().strip()))
            b = self._btn("浏览")
            a = self._btn("自动识别")

            def pick():
                p, _ = QtWidgets.QFileDialog.getOpenFileName(self, "选择应用程序", "", "可执行文件 (*.exe);;所有文件 (*.*)")
                if p:
                    ed.setText(p)
                    cfg.set(key, p)

            def auto():
                kind = key.rsplit(".", 1)[-1]
                p = _detect_app_path(kind)
                if p:
                    ed.setText(p)
                    cfg.set(key, p)
                else:
                    QtWidgets.QMessageBox.information(
                        self, "未找到",
                        "未能自动识别该程序路径，请点击「浏览」手动选择。\n"
                        "（提示：若程序正在运行，可先启动它后再点自动识别）")

            b.clicked.connect(pick)
            a.clicked.connect(auto)
            hl.addWidget(ed)
            hl.addWidget(b)
            hl.addWidget(a)
            return wrap

        st_mail = Stepper(int(cfg.get("mail.interval_s") or 120), 30, 600, 30, "秒")
        st_mail.changed.connect(lambda v: cfg.set("mail.interval_s", v))
        sw_code = ToggleSwitch(bool(cfg.get("mail.auto_copy_code", True)))
        sw_code.toggled.connect(lambda on: cfg.set("mail.auto_copy_code", on))

        sw_dnd = ToggleSwitch(bool(cfg.get("notify.dnd", False)))
        sw_dnd.toggled.connect(lambda on: cfg.set("notify.dnd", on))
        sw_merge = ToggleSwitch(bool(cfg.get("notify.merge", True)))
        sw_merge.toggled.connect(lambda on: cfg.set("notify.merge", on))
        dnd_time_w = QtWidgets.QWidget()
        dtl = QtWidgets.QHBoxLayout(dnd_time_w)
        dtl.setContentsMargins(0, 0, 0, 0)
        dtl.setSpacing(6)
        ed_dnd_s = self._line_input(str(cfg.get("notify.dnd_start", "") or ""), "如 23:00", width=76)
        ed_dnd_e = self._line_input(str(cfg.get("notify.dnd_end", "") or ""), "如 07:00", width=76)
        ed_dnd_s.editingFinished.connect(lambda: cfg.set("notify.dnd_start", ed_dnd_s.text().strip()))
        ed_dnd_e.editingFinished.connect(lambda: cfg.set("notify.dnd_end", ed_dnd_e.text().strip()))
        dtl.addWidget(ed_dnd_s)
        dtl.addWidget(QtWidgets.QLabel("至"))
        dtl.addWidget(ed_dnd_e)
        dtl.addWidget(QtWidgets.QLabel("（留空=不启用定时免打扰）"))

        notify = getattr(self.ctx, "notify", None)
        mute_wraps = []
        for app_key, app_name in (("qq", "QQ"), ("wechat", "微信"), ("mail", "邮件")):
            sw_m = ToggleSwitch(bool(notify.is_muted(app_key)) if notify is not None and hasattr(notify, "is_muted") else False)
            def _toggle_mute(on, k=app_key):
                if notify is not None and hasattr(notify, "set_muted"):
                    notify.set_muted(k, bool(on))
            sw_m.toggled.connect(_toggle_mute)
            mute_wraps.append((app_name, sw_m))
        btn_clear_hist = self._btn("清理通知历史")
        hist_wrap = QtWidgets.QWidget()
        hwl = QtWidgets.QHBoxLayout(hist_wrap)
        hwl.setContentsMargins(0, 0, 0, 0)
        hwl.setSpacing(8)
        hwl.addWidget(btn_clear_hist)
        hwl.addStretch(1)

        def _clear_hist():
            if notify is not None and hasattr(notify, "clear_history"):
                notify.clear_history()

        btn_clear_hist.clicked.connect(_clear_hist)

        lay.addWidget(_section_label("消息与邮件快捷打开路径"))
        lay.addWidget(_build_card([
            _setting_row("QQ 程序路径", path_picker("notify.open.qq", "C:/.../QQ.exe")),
            _setting_row("微信程序路径", path_picker("notify.open.wechat", "C:/.../Weixin.exe")),
            _setting_row("邮件客户端路径", path_picker("notify.open.mail", "C:/.../thunderbird.exe")),
            _setting_row("IMAP 邮件检查间隔", st_mail),
        ]))
        lay.addWidget(_section_label("通知反馈与免打扰"))
        lay.addWidget(_build_card([
            _setting_row("免打扰", sw_dnd, "开启后仅记录历史和角标，不弹窗、不闪任务栏；点击通知仍可打开应用"),
            _setting_row("定时免打扰", dnd_time_w, "支持跨午夜（如 23:00 至 07:00）"),
            _setting_row("自动合并同来源通知", sw_merge, "同一应用同一事件在时间窗内合并计数，不同应用不会误合并"),
            _setting_row("QQ 通知静音", mute_wraps[0][1], "仍可在灵动岛历史里查看，但不会弹出提醒"),
            _setting_row("微信通知静音", mute_wraps[1][1]),
            _setting_row("邮件通知静音", mute_wraps[2][1]),
            _setting_row("通知历史", hist_wrap, "可一键清空已聚合的通知记录与计数"),
        ]))
        lay.addWidget(_section_label("邮箱验证码"))
        lay.addWidget(_build_card([
            _setting_row("识别并自动复制验证码", sw_code,
                         "新邮件里出现 4~8 位验证码时在灵动岛放大显示，并自动复制到剪贴板（关掉则只提示不复制）"),
        ]))
        return box

    # ---------------- 翻译与代理 ----------------
    def _build_trans_net(self) -> QtWidgets.QWidget:
        box = QtWidgets.QWidget()
        lay = QtWidgets.QVBoxLayout(box)
        lay.setContentsMargins(0, 0, 0, 0)
        lay.setSpacing(12)

        ed_key = self._line_input(cfg.get("translate.api_key", ""), "sk-...", password=True, width=240)
        ed_key.editingFinished.connect(lambda: cfg.set("translate.api_key", ed_key.text().strip()))
        ed_url = self._line_input(cfg.get("translate.base_url", "https://api.deepseek.com"), "https://api.deepseek.com", width=240)
        ed_url.editingFinished.connect(lambda: cfg.set("translate.base_url", ed_url.text().strip()))
        # 模型名：下拉选择（可编辑，没抓取过也能手填），抓取到的列表存进配置下次直接用
        cmb_model = ChevronCombo()
        cmb_model.setStyleSheet(
            f"QComboBox{{background:{P.input};border:1px solid {P.border};border-radius:8px;"
            f"padding:0 24px 0 0;color:{P.text1}}}"
            f"QComboBox::drop-down{{border:none;width:22px}}"
            f"QComboBox::down-arrow{{image:none}}"
            f"QComboBox QLineEdit{{background:transparent;border:none;padding:0 0 0 10px;"
            f"margin:0;color:{P.text1}}}"
            f"QComboBox QAbstractItemView{{background:{P.card};border:1px solid {P.border};"
            f"border-radius:8px;padding:4px;outline:none;color:{P.text1}}}"
            f"QComboBox QAbstractItemView::item{{height:28px;padding-left:6px;border-radius:6px}}"
            f"QComboBox QAbstractItemView::item:hover{{background:{P.hover};color:{P.text1}}}"
            f"QComboBox QAbstractItemView::item:selected{{background:{P.hover};color:{P.text1}}}")
        cmb_model.setEditable(True)
        cmb_model.setFixedWidth(150)
        cmb_model.setInsertPolicy(QtWidgets.QComboBox.InsertPolicy.NoInsert)
        cmb_model.lineEdit().setPlaceholderText("例：deepseek-chat")
        cmb_model.setFocusPolicy(Qt.FocusPolicy.StrongFocus)
        model_now = str(cfg.get("translate.model") or "").strip()
        names = [str(x) for x in (cfg.get("translate.models", []) or [])]
        if model_now and model_now not in names:
            names.insert(0, model_now)
        cmb_model.addItems(names)
        cmb_model.setCurrentText(model_now)

        def _commit_model():
            txt = cmb_model.currentText().strip()
            if txt != str(cfg.get("translate.model") or "").strip():
                cfg.set("translate.model", txt)

        cmb_model.currentIndexChanged.connect(lambda _i: _commit_model())
        cmb_model.lineEdit().editingFinished.connect(_commit_model)
        btn_model = self._btn("抓取")
        btn_model.setToolTip("按上面的接口地址与 API Key 读取可用模型名")

        def _show_models(fetched: list[str]):
            btn_model.setEnabled(True)
            btn_model.setText("抓取")
            if not fetched:
                QtWidgets.QMessageBox.information(self, "没有模型", "接口没有返回模型列表，模型名可以直接手填。")
                return
            cfg.set("translate.models", fetched)       # 存下来，下次打开就是下拉列表
            cur = cmb_model.currentText().strip()
            cmb_model.blockSignals(True)
            cmb_model.clear()
            cmb_model.addItems(fetched)
            pick = cur if cur in fetched else (cur or fetched[0])
            cmb_model.setCurrentText(pick)
            cmb_model.blockSignals(False)
            if pick != cur:
                cfg.set("translate.model", pick)
            cmb_model.showPopup()

        def _fetch_models():
            key = str(cfg.get("translate.api_key") or "").strip()
            base = str(cfg.get("translate.base_url") or "").strip() or "https://api.deepseek.com"
            if not key:
                QtWidgets.QMessageBox.information(self, "还没有 API Key", "先填好上面的 API Key，再抓取模型名。")
                return
            btn_model.setEnabled(False)
            btn_model.setText("抓取中")

            def work():
                from ..services.translate import list_models
                try:
                    names = list_models(key, base)
                except Exception as e:   # noqa: BLE001
                    msg = str(e)[:140]
                    self._ui(lambda: (btn_model.setEnabled(True), btn_model.setText("抓取"),
                                QtWidgets.QMessageBox.warning(self, "抓取失败", msg)))
                    return
                self._ui(lambda: _show_models(names))

            run_bg(work, kind="net")

        btn_model.clicked.connect(_fetch_models)
        wrap_model = QtWidgets.QWidget()
        hl = QtWidgets.QHBoxLayout(wrap_model)
        hl.setContentsMargins(0, 0, 0, 0)
        hl.setSpacing(6)
        hl.addWidget(cmb_model)
        hl.addWidget(btn_model)

        ed_deck = self._line_input(cfg.get("learn.deck", ""), "留空 = Anki 的 Default 牌组", width=180)
        ed_deck.editingFinished.connect(lambda: cfg.set("learn.deck", ed_deck.text().strip()))
        ed_anki_url = self._line_input(cfg.get("learn.ankiconnect_url", ""), "留空 = 本机 127.0.0.1:8765", width=200)
        ed_anki_url.editingFinished.connect(lambda: cfg.set("learn.ankiconnect_url", ed_anki_url.text().strip()))
        sw_anki = ToggleSwitch(bool(cfg.get("learn.auto_sync", False)))
        sw_anki.toggled.connect(lambda on: cfg.set("learn.auto_sync", on))

        # ---- 实时字幕模型：本地检测 + 缺失时直接下载（约 626 MB，可断点续传）----
        from ..live.download import FILES as MODEL_FILES, ModelDownloader
        from ..live.paths import MODELS as MODEL_DIR

        lbl_model = QtWidgets.QLabel("")
        lbl_model.setFont(ui_font(12, W.Medium))
        lbl_model.setStyleSheet(f"color:{P.text1}")
        btn_check = self._btn("检测")
        btn_dl = self._btn("下载模型", primary=True)
        model_wrap = QtWidgets.QWidget()
        mdl = QtWidgets.QHBoxLayout(model_wrap)
        mdl.setContentsMargins(0, 0, 0, 0)
        mdl.setSpacing(8)
        mdl.addWidget(lbl_model)
        mdl.addWidget(btn_check)
        mdl.addWidget(btn_dl)
        mdl.addStretch(1)

        total_mb = sum(f[3] for f in MODEL_FILES) / 1e6
        downloader = ModelDownloader(self)

        def _scan_missing() -> list[str]:
            """不只是看文件在不在，也挡半截文件（下载中断留下的）。"""
            bad = []
            for rel, _repo, _name, size in MODEL_FILES:
                path = MODEL_DIR / rel
                try:
                    ok = path.exists() and path.stat().st_size >= size * 0.9
                except OSError:
                    ok = False
                if not ok:
                    bad.append(rel)
            return bad

        def _set_model_text(text: str, color: str | None = None):
            lbl_model.setText(text)
            lbl_model.setStyleSheet(f"color:{color or P.text1}")

        def _refresh_model():
            miss = _scan_missing()
            if miss:
                need = sum(f[3] for f in MODEL_FILES if f[0] in miss) / 1e6
                _set_model_text(f"未安装（缺 {len(miss)} 个文件，约 {need:.0f} MB）", theme.sem("warn").name())
                btn_dl.setEnabled(not downloader.running)
                btn_dl.setText("下载模型")
            else:
                _set_model_text(f"已就绪 · 约 {total_mb:.0f} MB", theme.sem("ok").name())
                btn_dl.setEnabled(False)
                btn_dl.setText("已安装")

        def _on_progress(f: float, text: str):
            _set_model_text(text, P.text2 if hasattr(P, "text2") else P.text1)

        def _on_finished(ok: bool, msg: str):
            btn_check.setEnabled(True)
            btn_dl.setText("下载模型")
            if ok:
                _refresh_model()
            else:
                _set_model_text("下载未完成：" + (msg or "网络错误"), theme.sem("danger").name())
                btn_dl.setEnabled(True)

        def _toggle_download():
            if downloader.running:
                downloader.cancel()
                btn_dl.setText("正在停止…")
                return
            btn_check.setEnabled(False)
            btn_dl.setEnabled(False)
            btn_dl.setText("取消下载")
            _set_model_text("准备下载…", P.text2 if hasattr(P, "text2") else P.text1)
            downloader.start()

        downloader.progress.connect(_on_progress)
        downloader.finished.connect(_on_finished)
        btn_check.clicked.connect(_refresh_model)
        btn_dl.clicked.connect(_toggle_download)
        _refresh_model()

        lay.addWidget(_section_label("实时字幕模型（本地）"))
        lay.addWidget(_build_card([
            _setting_row("日语识别模型", model_wrap,
                         "实时字幕靠这个离线模型识别日语，缺失时该功能无法启动"),
        ]))

        lay.addWidget(_section_label("AI 翻译（DeepSeek / OpenAI 兼容）"))
        lay.addWidget(_build_card([
            _setting_row("API Key", ed_key),
            _setting_row("接口地址", ed_url),
            _setting_row("模型名称", wrap_model, "点「抓取」读取接口支持的模型，之后可直接下拉选择"),
        ]))

        # ---- 实时字幕：句子级智能断句（独立 SentenceSegmenter 状态机）----
        seg_cfg = cfg.get("live.segment")
        if not isinstance(seg_cfg, dict):
            seg_cfg = {}
        sw_seg = ToggleSwitch(bool(seg_cfg.get("enabled", True)))

        def _on_seg_enabled(on: bool):
            cfg.set("live.segment.enabled", bool(on))

        sw_seg.toggled.connect(_on_seg_enabled)
        lay.addWidget(_section_label("实时字幕智能断句（翻译质量）"))
        lay.addWidget(_build_card([
            _setting_row("句子级智能断句", sw_seg,
                         "开启后把连续 ASR 文本按句末标点、接续词、日语谓语结尾与停顿时长合并成完整句再提交翻译，减少碎片与句子错位；关闭则回退旧行为（每段 VAD 直接作为一句翻译）。修改后需停止并重新开启实时字幕生效"),
        ]))

        # ---- 实时字幕悬浮窗（置顶字幕）：翻译时把字幕挂在所有窗口最前面，样式可调 ----
        ov = getattr(self.ctx, "overlay", None)
        ov_cfg = cfg.get("live.overlay")
        if not isinstance(ov_cfg, dict):
            ov_cfg = {}
        OV_DEF = {"enabled": True, "font_family": "Microsoft YaHei UI", "font_size": 30,
                  "fill_color": "#FFFFFF", "outline_color": "#000000", "outline_width": 3,
                  "show_jp": True, "smart_split": True, "click_through": False}

        def _ov_apply(preview: bool = True):
            if ov is None:
                return
            try:
                if preview:
                    ov.preview()
                else:
                    ov.apply_cfg()
            except Exception:  # noqa: BLE001
                pass

        sw_ov = ToggleSwitch(bool(ov_cfg.get("enabled", OV_DEF["enabled"])))

        def _on_ov_enabled(on: bool):
            cfg.set("live.overlay.enabled", bool(on))
            _ov_apply(True)

        sw_ov.toggled.connect(_on_ov_enabled)

        ov_font = QtWidgets.QFontComboBox()
        ov_font.setCurrentFont(QtGui.QFont(str(ov_cfg.get("font_family") or OV_DEF["font_family"])))
        ov_font.setFixedHeight(30)
        ov_font.setMinimumWidth(230)
        ov_font.setStyleSheet(
            f"QComboBox{{background:{P.seg_bg};color:{P.text1};border:1px solid {P.border};"
            f"border-radius:8px;padding:0 10px}}"
            f"QComboBox QAbstractItemView{{background:{P.card};color:{P.text1};"
            f"selection-background-color:{P.hover};outline:none}}"
        )

        def _on_ov_font(f: QtGui.QFont):
            cfg.set("live.overlay.font_family", str(f.family()))
            _ov_apply(True)

        ov_font.currentFontChanged.connect(_on_ov_font)

        def _ov_int(key: str, lo: int, hi: int) -> int:
            try:
                v = int(ov_cfg.get(key, OV_DEF[key]))
            except (TypeError, ValueError):
                v = OV_DEF[key]
            return max(lo, min(hi, v))

        ov_size = QtWidgets.QSlider(Qt.Orientation.Horizontal)
        ov_size.setRange(12, 96)
        ov_size.setValue(_ov_int("font_size", 12, 96))
        ov_size.setFixedWidth(180)
        ov_size_lbl = QtWidgets.QLabel(f"{ov_size.value()} px")
        ov_size_lbl.setFixedWidth(48)
        ov_size_lbl.setFont(ui_font(12.5, W.Medium, num=True))
        ov_size_lbl.setStyleSheet(f"color:{P.text1}")
        ov_size_wrap = QtWidgets.QWidget()
        osl = QtWidgets.QHBoxLayout(ov_size_wrap)
        osl.setContentsMargins(0, 0, 0, 0)
        osl.setSpacing(8)
        osl.addWidget(ov_size)
        osl.addWidget(ov_size_lbl)

        def _on_ov_size(v: int):
            ov_size_lbl.setText(f"{v} px")
            cfg.set("live.overlay.font_size", int(v))
            _ov_apply(True)

        ov_size.valueChanged.connect(_on_ov_size)

        def _ov_color_row(key: str, title: str, fallback: str) -> QtWidgets.QWidget:
            st = {"v": str(ov_cfg.get(key) or fallback)}
            chip = QtWidgets.QLabel()
            chip.setFixedSize(46, 22)
            btn = self._btn("选择颜色…")
            wrap = QtWidgets.QWidget()
            hl = QtWidgets.QHBoxLayout(wrap)
            hl.setContentsMargins(0, 0, 0, 0)
            hl.setSpacing(8)

            def _paint():
                qc = QtGui.QColor(st["v"])
                if not qc.isValid():
                    qc = QtGui.QColor(fallback)
                    st["v"] = fallback
                chip.setStyleSheet(
                    f"background:{st['v']};border-radius:11px;border:1px solid {P.border}")

            def _pick():
                from .colorpicker import ColorPicker
                dlg = ColorPicker(self, P, title, st["v"])
                if dlg.exec():
                    st["v"] = dlg.color().name()
                    _paint()
                    cfg.set(key, st["v"])
                    _ov_apply(True)

            btn.clicked.connect(_pick)
            _paint()
            hl.addWidget(chip)
            hl.addWidget(btn)
            hl.addStretch(1)
            return wrap

        ov_fill_wrap = _ov_color_row("live.overlay.fill_color", "字内颜色", OV_DEF["fill_color"])
        ov_out_wrap = _ov_color_row("live.overlay.outline_color", "字边框颜色", OV_DEF["outline_color"])

        ov_ow = Stepper(_ov_int("outline_width", 0, 16), 0, 16, 1, "px")

        def _on_ov_ow(v: int):
            cfg.set("live.overlay.outline_width", int(v))
            _ov_apply(True)

        ov_ow.changed.connect(_on_ov_ow)

        sw_ov_jp = ToggleSwitch(bool(ov_cfg.get("show_jp", OV_DEF["show_jp"])))

        def _on_ov_jp(on: bool):
            cfg.set("live.overlay.show_jp", bool(on))
            _ov_apply(True)

        sw_ov_jp.toggled.connect(_on_ov_jp)

        sw_ov_smart = ToggleSwitch(bool(ov_cfg.get("smart_split", OV_DEF["smart_split"])))

        def _on_ov_smart(on: bool):
            cfg.set("live.overlay.smart_split", bool(on))
            _ov_apply(True)

        sw_ov_smart.toggled.connect(_on_ov_smart)

        sw_ov_lock = ToggleSwitch(bool(ov_cfg.get("click_through", OV_DEF["click_through"])))

        def _on_ov_lock(on: bool):
            cfg.set("live.overlay.click_through", bool(on))
            if ov is not None:
                try:
                    ov.apply_cfg()
                    if not on:
                        ov.preview()
                except Exception:  # noqa: BLE001
                    pass

        sw_ov_lock.toggled.connect(_on_ov_lock)

        btn_ov_reset = self._btn("恢复默认位置（屏幕底部居中）")

        def _ov_reset():
            cfg.set("live.overlay.x", -1, save=False)
            cfg.set("live.overlay.y", -1)
            if ov is not None:
                try:
                    ov.reset_position()
                    ov.preview()
                except Exception:  # noqa: BLE001
                    pass

        btn_ov_reset.clicked.connect(_ov_reset)

        lay.addWidget(_section_label("实时字幕悬浮窗（置顶字幕）"))
        lay.addWidget(_build_card([
            _setting_row("翻译时置顶显示字幕", sw_ov,
                         "开启后实时字幕翻译会额外以悬浮字幕挂在所有窗口最前面（含全屏视频）；关闭则只在灵动岛与翻译页显示"),
            _setting_row("字体", ov_font, "中文译文与日语原文共用此字体；日语原文自动缩小为 62%"),
            _setting_row("字号", ov_size_wrap, "中文译文字号（12–96 px）；调整时屏幕上会用示例字幕实时预览"),
            _setting_row("字内颜色", ov_fill_wrap, "文字内部的填充颜色"),
            _setting_row("字边框颜色", ov_out_wrap, "文字描边颜色，亮色或花哨画面上更容易看清"),
            _setting_row("边框粗细", ov_ow, "0 = 不描边；一般 2–4 px 最清晰"),
            _setting_row("同时显示日语原文", sw_ov_jp, "关闭后只显示中文译文"),
            _setting_row("字幕智能折行（排版）", sw_ov_smart,
                         "开启后按句末标点、逗号与日语语法边界断句/折行，长句均衡分行，不再从词中间硬切；关闭则按宽度逐字硬折。"),
            _setting_row("锁定位置（鼠标穿透）", sw_ov_lock,
                         "开启后鼠标点击会穿过悬浮字幕，不再挡住下方视频操作；要关闭请回到这里。位置可直接拖动悬浮字幕调整并自动记住"),
            _setting_row("悬浮字幕位置", btn_ov_reset, "默认在屏幕底部居中；拖动后位置自动保存，也可在悬浮字幕上右键 →「重新居中」"),
        ]))

        # ---- Anki：连接状态 / 牌组 / 手工推送，单独成段，不再和翻译设置混在一起 ----
        lbl_anki = QtWidgets.QLabel("")
        lbl_anki.setFont(ui_font(12, W.Medium))
        lbl_anki.setStyleSheet(f"color:{P.text1}")
        btn_test = self._btn("测试连接")
        btn_push = self._btn("推送未同步", primary=True)
        anki_wrap = QtWidgets.QWidget()
        awl = QtWidgets.QHBoxLayout(anki_wrap)
        awl.setContentsMargins(0, 0, 0, 0)
        awl.setSpacing(8)
        awl.addWidget(lbl_anki)
        awl.addWidget(btn_test)
        awl.addWidget(btn_push)
        awl.addStretch(1)

        def _set_state(text: str, color: str | None = None):
            lbl_anki.setText(text)
            lbl_anki.setStyleSheet(f"color:{color or P.text1}")

        def _counts() -> tuple[int, int]:
            try:
                return len(self.ctx.learn.cards()), len(self.ctx.learn.unsynced_ids())
            except Exception:   # noqa: BLE001
                return 0, 0

        def _refresh_counts():
            total, todo = _counts()
            if total == 0:
                _set_state("单词本还是空的", P.text2 if hasattr(P, "text2") else P.text1)
            elif todo:
                _set_state(f"{total} 条生词 · {todo} 条待推送")
            else:
                _set_state(f"{total} 条生词 · 已全部推送")

        def _test_anki():
            url = ed_anki_url.text().strip()
            want = ed_deck.text().strip() or "Default"
            btn_test.setEnabled(False)
            _set_state("连接中…", P.text2 if hasattr(P, "text2") else P.text1)

            def work():
                from ..learn.anki import AnkiConnect
                try:
                    cli = AnkiConnect(url, timeout=4.0)
                    ver = cli.version()
                    decks = cli.deck_names()
                except Exception as e:      # noqa: BLE001
                    msg = str(e)[:52]
                    self._ui(lambda: (btn_test.setEnabled(True),
                                _set_state("未连接：" + msg, theme.sem("danger").name())))
                    return
                has = want in decks
                tip = f"Anki 已连接 · v{ver} · {len(decks)} 个牌组"
                if not has:
                    tip += f"（「{want}」尚未创建，推送时自动建）"
                self._ui(lambda: (btn_test.setEnabled(True),
                            _set_state(tip, theme.sem("ok").name())))

            run_bg(work, kind="net")

        def _push():
            try:
                ids = self.ctx.learn.unsynced_ids()
            except Exception:   # noqa: BLE001
                ids = []
            if not ids:
                _refresh_counts()
                return
            btn_push.setEnabled(False)
            _set_state(f"推送 {len(ids)} 条…", P.text2 if hasattr(P, "text2") else P.text1)

            def work():
                try:
                    self.ctx.learn.push_cards(ids)
                except Exception as e:      # noqa: BLE001
                    msg = str(e)[:52]
                    self._ui(lambda: (btn_push.setEnabled(True),
                                _set_state("推送失败：" + msg, theme.sem("danger").name())))
                    return
                self._ui(lambda: (btn_push.setEnabled(True), _refresh_counts()))

            run_bg(work, kind="net")

        btn_test.clicked.connect(_test_anki)
        btn_push.clicked.connect(_push)
        _refresh_counts()

        lay.addWidget(_section_label("Anki 生词同步"))
        lay.addWidget(_build_card([
            _setting_row("牌组", ed_deck, "生词进这个牌组；留空用 Default，不存在时自动创建"),
            _setting_row("AnkiConnect 地址", ed_anki_url, "桌面 Anki 留空即可；手机 AnkiConnect Android 填电脑IP:8765"),
            _setting_row("自动同步", sw_anki, "加词后自动推送，需要 Anki 正在运行"),
            _setting_row("连接与推送", anki_wrap, "先把生词加进单词本，这里会显示待推送数量"),
        ]))

        ed_clash = self._line_input(cfg.get("clash.config_dir", ""), "%APPDATA%/...", width=240)
        ed_clash.editingFinished.connect(lambda: cfg.set("clash.config_dir", ed_clash.text().strip()))
        ed_port = self._line_input(str(cfg.get("clash.proxy_port", 7897)), "7897", width=100)
        ed_port.editingFinished.connect(
            lambda: cfg.set("clash.proxy_port", int(ed_port.text())) if ed_port.text().isdigit() else None
        )

        lay.addWidget(_section_label("Clash Verge 代理"))
        lay.addWidget(_build_card([
            _setting_row("Clash 配置目录", ed_clash),
            _setting_row("系统代理端口", ed_port),
        ]))
        return box

    # ---------------- 天气与股票 ----------------
    def _build_info(self) -> QtWidgets.QWidget:
        box = QtWidgets.QWidget()
        lay = QtWidgets.QVBoxLayout(box)
        lay.setContentsMargins(0, 0, 0, 0)
        lay.setSpacing(12)

        ed_city = self._line_input(cfg.get("weather.city", "上海"), "上海", width=160)
        ed_city.editingFinished.connect(lambda: (cfg.set("weather.city", ed_city.text().strip()), self.ctx.weather.refresh()))
        ed_owm = self._line_input(cfg.get("weather.api_key", ""), "留空使用免费 Open-Meteo", password=True, width=220)
        ed_owm.editingFinished.connect(lambda: (cfg.set("weather.api_key", ed_owm.text().strip()), self.ctx.weather.refresh()))
        st_w_iv = Stepper(int(cfg.get("weather.interval_min") or 15), 5, 120, 5, "分钟")
        st_w_iv.changed.connect(lambda v: cfg.set("weather.interval_min", v))

        lay.addWidget(_section_label("天气"))
        lay.addWidget(_build_card([
            _setting_row("默认城市", ed_city),
            _setting_row("OpenWeather Key", ed_owm),
            _setting_row("天气刷新间隔", st_w_iv),
        ]))

        st_stk_iv = Stepper(int(cfg.get("stocks.interval") or 5), 2, 60, 1, "秒")
        st_stk_iv.changed.connect(lambda v: cfg.set("stocks.interval", v))
        st_pct = Stepper(int(float(cfg.get("stocks.pct_alert") or 3)), 1, 20, 1, "%")
        st_pct.changed.connect(lambda v: cfg.set("stocks.pct_alert", float(v)))

        sw_stk_alert = ToggleSwitch(bool(cfg.get("stocks.alert_enabled", True)))
        sw_stk_alert.toggled.connect(lambda on: cfg.set("stocks.alert_enabled", on))
        lay.addWidget(_section_label("自选股"))
        lay.addWidget(_build_card([
            _setting_row("自选股票提醒", sw_stk_alert),
            _setting_row("交易时段行情间隔", st_stk_iv),
            _setting_row("涨跌幅提醒步长", st_pct),
        ]))
        return box

    # ---------------- 待办与日程 ----------------
    def _build_todo_schedule(self) -> QtWidgets.QWidget:
        box = QtWidgets.QWidget()
        lay = QtWidgets.QVBoxLayout(box)
        lay.setContentsMargins(0, 0, 0, 0)
        lay.setSpacing(12)

        btn_open_todo = self._btn("打开待办页")
        btn_open_todo.clicked.connect(lambda: (self.ctx.island.expand("todo"), self.ctx.island.raise_()))
        btn_open_sch = self._btn("打开日程页")
        btn_open_sch.clicked.connect(lambda: (self.ctx.island.expand("schedule"), self.ctx.island.raise_()))

        sw_todo = ToggleSwitch(bool(cfg.get("todo.reminder", True)))
        sw_todo.toggled.connect(lambda on: cfg.set("todo.reminder", on))
        st_todo = Stepper(int(cfg.get("todo.lead_min") or 10), 1, 120, 5, "分钟")
        st_todo.changed.connect(lambda v: cfg.set("todo.lead_min", v))

        sw_sch = ToggleSwitch(bool(cfg.get("schedule.reminder", True)))
        sw_sch.toggled.connect(lambda on: cfg.set("schedule.reminder", on))
        st_sch = Stepper(int(cfg.get("schedule.lead_min") or 10), 1, 120, 5, "分钟")
        st_sch.changed.connect(lambda v: cfg.set("schedule.lead_min", v))

        lay.addWidget(_section_label("待办事项"))
        lay.addWidget(_build_card([
            _setting_row("打开待办", btn_open_todo),
            _setting_row("到期提醒", sw_todo),
            _setting_row("提前提醒", st_todo),
        ]))
        lay.addWidget(_section_label("日程"))
        lay.addWidget(_build_card([
            _setting_row("打开日程", btn_open_sch),
            _setting_row("日程提醒", sw_sch),
            _setting_row("提前提醒", st_sch),
        ]))
        return box

    # ---------------- AI 额度 ----------------
    def _build_ai_usage(self) -> QtWidgets.QWidget:
        from wisland.core.bg import run_bg
        import json as _json
        import urllib.request as _ur

        box = QtWidgets.QWidget()
        lay = QtWidgets.QVBoxLayout(box)
        lay.setContentsMargins(0, 0, 0, 0)
        lay.setSpacing(12)

        btn_open = self._btn("打开 AI 额度页")
        btn_open.clicked.connect(lambda: (self.ctx.island.expand("usage"), self.ctx.island.raise_()))

        sw_codex = ToggleSwitch(bool(cfg.get("usage.show_codex", True)))
        sw_codex.toggled.connect(lambda on: (cfg.set("usage.show_codex", on), _refresh_usage_page()))
        sw_ds = ToggleSwitch(bool(cfg.get("usage.show_deepseek", True)))
        sw_ds.toggled.connect(lambda on: (cfg.set("usage.show_deepseek", on), _refresh_usage_page()))
        sw_alert = ToggleSwitch(bool(cfg.get("usage.low_alert", True)))
        sw_alert.toggled.connect(lambda on: cfg.set("usage.low_alert", on))
        st_thresh = Stepper(int(cfg.get("usage.alert_threshold") or 10), 1, 500, 5, "元")
        st_thresh.changed.connect(lambda v: cfg.set("usage.alert_threshold", v))

        ed_ds = self._line_input(cfg.get("translate.api_key", ""), "sk-...", width=240, password=True)
        ed_ds.editingFinished.connect(lambda: cfg.set("translate.api_key", ed_ds.text().strip()))

        prov_box = QtWidgets.QWidget()
        prov_lay = QtWidgets.QVBoxLayout(prov_box)
        prov_lay.setContentsMargins(0, 0, 0, 0)
        prov_lay.setSpacing(6)

        def _refresh_usage_page():
            pg = getattr(self.ctx, "pages", {}).get("usage")
            if pg and pg.inner is not None and hasattr(pg.inner, "rebuild_cards"):
                pg.inner.rebuild_cards()
                pg.inner.refresh()

        def _rebuild_provs():
            while prov_lay.count():
                it = prov_lay.takeAt(0)
                if it.widget():
                    it.widget().deleteLater()
            provs = list(cfg.get("usage.providers") or [])
            if not provs:
                return
            rows = []
            for idx, pv in enumerate(provs):
                b_del = self._btn("删除")
                b_del.clicked.connect(lambda _=False, i=idx: _del_prov(i))
                rows.append(_setting_row(
                    str(pv.get("name") or "未命名"),
                    b_del,
                    str(pv.get("url") or ""),
                ))
            prov_lay.addWidget(_build_card(rows))

        def _del_prov(idx: int):
            provs = list(cfg.get("usage.providers") or [])
            if 0 <= idx < len(provs):
                provs.pop(idx)
                cfg.set("usage.providers", provs)
                _rebuild_provs()
                _refresh_usage_page()

        def _add_prov():
            dlg = QtWidgets.QDialog(self)
            dlg.setWindowTitle("添加 API 供应商")
            dlg.setMinimumWidth(420)
            fl = QtWidgets.QFormLayout(dlg)
            ed_n = QtWidgets.QLineEdit()
            ed_n.setPlaceholderText("例如：GPT / Gemini / 通义千问 / 中转站")
            ed_u = QtWidgets.QLineEdit()
            ed_u.setPlaceholderText("例如：https://api.openai.com/v1")
            ed_k = QtWidgets.QLineEdit()
            ed_k.setEchoMode(QtWidgets.QLineEdit.EchoMode.Password)
            ed_k.setPlaceholderText("sk-... 或 AIza...")
            fl.addRow("名称：", ed_n)
            fl.addRow("接口地址：", ed_u)
            fl.addRow("API Key：", ed_k)
            bb = QtWidgets.QDialogButtonBox(
                QtWidgets.QDialogButtonBox.StandardButton.Ok | QtWidgets.QDialogButtonBox.StandardButton.Cancel
            )
            bb.button(QtWidgets.QDialogButtonBox.StandardButton.Ok).setText("添加")
            bb.button(QtWidgets.QDialogButtonBox.StandardButton.Cancel).setText("取消")
            bb.accepted.connect(dlg.accept)
            bb.rejected.connect(dlg.reject)
            fl.addRow(bb)
            if dlg.exec() == QtWidgets.QDialog.DialogCode.Accepted:
                name = ed_n.text().strip()
                url = ed_u.text().strip().rstrip("/")
                key = ed_k.text().strip()
                if name and url and key:
                    provs = list(cfg.get("usage.providers") or [])
                    provs.append({"name": name, "url": url, "key": key})
                    cfg.set("usage.providers", provs)
                    _rebuild_provs()
                    _refresh_usage_page()

        btn_add = self._btn("+ 添加")
        btn_add.clicked.connect(_add_prov)
        _rebuild_provs()

        lay.addWidget(_section_label("额度监控与预警"))
        lay.addWidget(_build_card([
            _setting_row("AI 额度面板", btn_open),
            _setting_row("Codex 额度", sw_codex),
            _setting_row("DeepSeek 额度", sw_ds, "统计翻译与实时字幕消耗并查询账户余额"),
            _setting_row("DeepSeek API Key", ed_ds, "支持余额查询与 AI 翻译"),
            _setting_row("低余额预警", sw_alert, "余额低于设定阈值时标记预警"),
            _setting_row("预警阈值", st_thresh),
        ]))
        lay.addWidget(_section_label("自定义 API 供应商（在灵动岛用量页独立显示）"))
        lay.addWidget(_build_card([_setting_row("新增供应商", btn_add, "支持 GPT、Gemini、千问及任意 OpenAI 兼容中转站")]))
        lay.addWidget(prov_box)
        return box

    # ---------------- 功能状态诊断 ----------------
    def _build_diagnostics(self) -> QtWidgets.QWidget:
        from ..core import diagnostics as diag

        box = QtWidgets.QWidget()
        lay = QtWidgets.QVBoxLayout(box)
        lay.setContentsMargins(0, 0, 0, 0)
        lay.setSpacing(12)

        view = QtWidgets.QPlainTextEdit()
        view.setReadOnly(True)
        view.setMinimumHeight(360)
        view.setFont(QtGui.QFont("Consolas", 10) if os.name == "nt" else QtGui.QFontDatabase.systemFont(
            QtGui.QFontDatabase.SystemFont.FixedFont))
        view.setStyleSheet(
            f"QPlainTextEdit{{background:{P.card};border:1px solid {P.border};border-radius:10px;"
            f"color:{P.text1};padding:10px}}")
        lbl_time = QtWidgets.QLabel("")
        lbl_time.setFont(ui_font(11.5))
        lbl_time.setStyleSheet(f"color:{P.text3};background:transparent")
        btn_refresh = self._btn("刷新诊断")
        btn_copy = self._btn("复制诊断信息", primary=True)

        state = {"text": ""}

        def refresh():
            rows = diag.collect(self.ctx)
            txt = diag.format_report(rows)
            state["text"] = txt
            view.setPlainText(txt)
            import time as _t
            lbl_time.setText("最近刷新：" + _t.strftime("%H:%M:%S") + " · 诊断只读，不修改任何配置")
            return rows

        def copy_report():
            if not state["text"]:
                refresh()
            QtWidgets.QApplication.clipboard().setText(state["text"])
            btn_copy.setText("已复制")
            QtCore.QTimer.singleShot(1400, lambda: btn_copy.setText("复制诊断信息") if btn_copy is not None else None)

        btn_refresh.clicked.connect(refresh)
        btn_copy.clicked.connect(copy_report)
        self._diag_view = view
        self.refresh_diagnostics = refresh

        act = QtWidgets.QWidget()
        al = QtWidgets.QHBoxLayout(act)
        al.setContentsMargins(0, 0, 0, 0)
        al.setSpacing(8)
        al.addWidget(btn_refresh)
        al.addWidget(btn_copy)
        al.addWidget(lbl_time)
        al.addStretch(1)

        lay.addWidget(_build_card([_setting_row("运行状态总览", act)]))
        lay.addWidget(view)
        refresh()
        return box

    # ---------------- 关于与更新 ----------------
    def _build_about(self) -> QtWidgets.QWidget:
        from wisland.core.bg import run_bg
        from wisland.services import updater
        from wisland.services.updater import APP_VERSION, RELEASES_URL, REPO_URL

        box = QtWidgets.QWidget()
        lay = QtWidgets.QVBoxLayout(box)
        lay.setContentsMargins(0, 0, 0, 0)
        lay.setSpacing(12)

        lbl_status = QtWidgets.QLabel(f"当前版本：v{APP_VERSION}")
        lbl_status.setFont(ui_font(12))
        lbl_status.setStyleSheet(f"color:{P.text2}")

        btn_check = self._btn("检查更新", primary=True)
        btn_repo = self._btn("打开 GitHub")
        btn_repo.clicked.connect(lambda: os.startfile(REPO_URL))  # noqa: S606
        btn_uninst = self._btn("卸载软件")

        # 下载进度卡片：默认隐藏，下载时展开；取消按钮与进度条同一行
        bar = _DownloadBar()
        btn_cancel = self._btn("取消下载")
        dl_card = _card_frame()
        dl_lay = QtWidgets.QHBoxLayout(dl_card)
        dl_lay.setContentsMargins(16, 10, 14, 10)
        dl_lay.setSpacing(14)
        dl_lay.addWidget(bar, 1)
        dl_lay.addWidget(btn_cancel, 0, Qt.AlignmentFlag.AlignVCenter)
        dl_card.setVisible(False)
        dl_sig = _DownloadSignals(self)          # 保活：后台线程只通过它回主线程

        def _launch_uninstall():
            from wisland.core.config import ROOT
            # 安装包由 Inno Setup 生成，卸载器是 unins000.exe（Uninstall.exe 只是它的别名）
            for name in ("Uninstall.exe", "unins000.exe"):
                un = ROOT / name
                if un.is_file():
                    os.startfile(str(un))  # noqa: S606
                    return
            QtWidgets.QMessageBox.information(self, "提示", "当前目录未找到卸载程序，可在「Windows 设置 → 应用 → 已安装的应用」里卸载。")

        btn_uninst.clicked.connect(_launch_uninstall)

        act = QtWidgets.QWidget()
        al = QtWidgets.QHBoxLayout(act)
        al.setContentsMargins(0, 0, 0, 0)
        al.setSpacing(8)
        al.addWidget(btn_check)
        al.addWidget(btn_repo)
        al.addWidget(btn_uninst)

        dl_state: dict = {"job": None, "path": ""}

        def _reset_ui(keep_text: bool = False):
            btn_cancel.setEnabled(True)
            btn_check.setEnabled(True)
            btn_check.setText("检查更新")
            # 完成态先停留一下再收起，让人看到 100% / 校验通过
            if dl_card.isVisible():
                QtCore.QTimer.singleShot(1100, lambda: self._alive() and dl_card.setVisible(False))
            if not keep_text:
                lbl_status.setText(f"当前版本：v{APP_VERSION}")

        def _on_progress(received: int, total: int, speed: float):
            if not self._alive():
                return
            bar.set_progress(received, total, speed)

        def _install_now(path: str):
            """真正安装：先退出自己，再由独立进程启动安装器，装完自动重新打开。"""
            r = QtWidgets.QMessageBox.question(
                self, "安装更新",
                "更新包已下载并通过校验。\n\n"
                "接下来会先退出灵动moss，再启动安装程序；安装完成后自动重新打开。\n现在开始吗？",
            )
            if r != QtWidgets.QMessageBox.StandardButton.Yes:
                lbl_status.setText(f"更新包已保存：{path}")
                return
            if not updater.launch_after_exit(path, restart=True):
                QtWidgets.QMessageBox.warning(self, "无法启动安装",
                                              "没能启动安装程序，请手动打开：\n" + path)
                return
            lbl_status.setText("正在退出并安装…")
            QtCore.QTimer.singleShot(300, lambda: QtWidgets.QApplication.instance().quit())

        def _install_tree(root: str):
            """绿色包就地覆盖升级：退出后用新文件覆盖安装目录，保留配置与数据。"""
            r = QtWidgets.QMessageBox.question(
                self, "覆盖升级",
                "这个更新包是免安装的绿色包。\n\n"
                "接下来会先退出灵动moss，再用新版本文件覆盖当前安装目录"
                "（config.json、data、models 全部保留），完成后自动重新打开。\n现在开始吗？",
            )
            if r != QtWidgets.QMessageBox.StandardButton.Yes:
                lbl_status.setText(f"更新包已解压到：{root}")
                return
            if not updater.launch_after_exit(root, restart=True):
                QtWidgets.QMessageBox.warning(self, "无法覆盖升级",
                                              "没能启动升级进程，请手动把目录内容复制到：\n"
                                              + str(updater.ROOT))
                return
            lbl_status.setText("正在退出并覆盖升级…")
            QtCore.QTimer.singleShot(300, lambda: QtWidgets.QApplication.instance().quit())

        def _offer_install(path: str):
            if path.lower().endswith(".zip"):
                lbl_status.setText("正在解压更新包…")
                try:
                    folder = updater.extract_zip(path)
                except Exception as exc:  # noqa: BLE001
                    lbl_status.setText(f"解压失败：{exc}")
                    return
                installer = updater.find_installer(folder)
                if installer:
                    lbl_status.setText(f"已解压到 {folder}")
                    _install_now(installer)
                    return
                from ..services.apply_update import find_app_root
                root = find_app_root(folder)
                if root:
                    lbl_status.setText(f"已解压到 {folder}")
                    _install_tree(root)
                else:
                    lbl_status.setText(f"已解压到 {folder}（未找到程序目录，可手动替换）")
                    os.startfile(folder)  # noqa: S606
                return
            _install_now(path)

        def _on_dl_done(path: str):
            if not self._alive():
                return
            dl_state["job"] = None
            dl_state["path"] = path
            bar.finish(True)
            btn_cancel.setVisible(False)          # 完成态不再提供"取消"
            _reset_ui(keep_text=True)
            lbl_status.setText(f"下载完成并通过校验：{os.path.basename(path)}")
            _offer_install(path)

        def _on_dl_failed(msg: str, cancelled: bool):
            if not self._alive():
                return
            dl_state["job"] = None
            bar.finish(False, "已取消" if cancelled else "下载失败")
            btn_cancel.setVisible(False)
            _reset_ui(keep_text=True)
            if cancelled:
                lbl_status.setText("已取消下载（已下载部分保留，下次继续）")
            else:
                lbl_status.setText(f"下载失败：{msg}")

        def _start_download(asset_url: str, asset_name: str, sha: str, size: int):
            dst = os.path.join(os.path.expanduser("~"), "Downloads", asset_name)
            sig = dl_sig
            job = updater.Download(asset_url, dst, expected_sha256=sha, expected_size=size,
                                   progress=lambda r, t, s: sig.progress.emit(int(r), int(t), float(s)),
                                   log=lambda m: None)
            dl_state["job"] = job

            bar.start(asset_name)
            dl_card.setVisible(True)
            btn_cancel.setVisible(True)
            btn_cancel.setEnabled(True)
            btn_cancel.setText("取消下载")
            btn_check.setEnabled(False)
            btn_check.setText("下载中...")
            lbl_status.setText(f"正在下载 {asset_name}（自动选线路，支持断点续传）…")

            def _work():
                try:
                    path = job.run()
                except updater.DownloadCancelled:
                    sig.failed.emit("已取消", True)
                    return
                except Exception as exc:  # noqa: BLE001
                    sig.failed.emit(str(exc), False)
                    return
                sig.finished.emit(path)

            run_bg(_work, on_error=lambda e: sig.failed.emit(str(e), False), kind="net")

        def _cancel_download():
            job = dl_state.get("job")
            if job is not None:
                job.cancel()
                btn_cancel.setEnabled(False)
                lbl_status.setText("正在取消…（已下载部分会保留，下次续传）")

        btn_cancel.clicked.connect(_cancel_download)
        dl_sig.progress.connect(_on_progress)
        dl_sig.finished.connect(_on_dl_done)
        dl_sig.failed.connect(_on_dl_failed)

        def _on_done(res: dict):
            if not self._alive():          # 窗口已关闭：不要再动控件，也不要弹窗
                return
            btn_check.setEnabled(True)
            btn_check.setText("检查更新")
            if not res.get("ok"):
                lbl_status.setText(f"检查失败：{res.get('error', '网络错误')}")
                return
            if res.get("has_update"):
                latest = res.get("latest", "")
                asset_url = res.get("asset_url") or ""
                asset_name = res.get("asset_name") or f"wisland-{latest}.exe"
                lbl_status.setText(f"发现新版本：{latest}（当前 v{APP_VERSION}）")
                if asset_url:
                    r = QtWidgets.QMessageBox.question(
                        self, "发现新版本",
                        f"检测到新版本 {latest}（当前 v{APP_VERSION}）。\n是否立即下载更新？"
                        "（自动选线路，下载完成后校验，再退出安装）",
                    )
                    if r == QtWidgets.QMessageBox.StandardButton.Yes:
                        _start_download(asset_url, asset_name,
                                        res.get("asset_sha256") or "", int(res.get("asset_size") or 0))
                else:
                    r = QtWidgets.QMessageBox.question(
                        self, "发现新版本",
                        f"检测到新版本 {latest}（当前 v{APP_VERSION}）。\n是否前往 GitHub Releases 页面下载？",
                    )
                    if r == QtWidgets.QMessageBox.StandardButton.Yes:
                        os.startfile(res.get("url") or RELEASES_URL)  # noqa: S606
            else:
                lbl_status.setText(f"已是最新版本（v{APP_VERSION}）")

        def _do_check():
            btn_check.setEnabled(False)
            btn_check.setText("检查中...")
            lbl_status.setText("正在连接 GitHub 检查更新...")
            run_bg(updater.check_github_update, on_done=_on_done,
                   on_error=lambda e: _on_done({"ok": False, "error": str(e)}), kind="net")

        sw_auto_upd = ToggleSwitch(bool(cfg.get("updates.auto_check", True)))
        sw_auto_upd.toggled.connect(lambda on: cfg.set("updates.auto_check", on))

        btn_check.clicked.connect(_do_check)
        lay.addWidget(_build_card([
            _setting_row("灵动moss (Wisland)", act, REPO_URL),
            _setting_row("启动时自动检测更新", sw_auto_upd),
            _setting_row("版本状态", lbl_status),
        ]))
        lay.addWidget(dl_card)
        return box

    def closeEvent(self, e):
        try:
            theme.changed.disconnect(self._on_theme_changed)
        except (RuntimeError, TypeError):
            pass
        self.closed.emit()
        super().closeEvent(e)
        QtCore.QTimer.singleShot(150, lambda: trim_working_set(collect=True))
