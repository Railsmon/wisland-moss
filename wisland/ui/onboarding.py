# -*- coding: utf-8 -*-
"""首次启动引导：4 步轻量向导。

设计目标：
- 先让用户看懂灵动moss 是什么、怎么用，再完成少量基础选择；
- 位置 / 主题 / Dock 与开机启动 / 功能导览全部可选、可跳过、之后可在设置中修改；
- 不强制填写 API Key、代理或下载字幕模型；
- 完成后写入 ui.onboarded，不重复弹出；老用户升级不会触发。
"""
from __future__ import annotations

from PySide6 import QtCore, QtGui, QtWidgets

from ..core.config import cfg
from .icon import app_icon
from .theme import G, W, apply_mode, settings_palette, ui_font

Qt = QtCore.Qt


def _qss_bg(c: str, alpha: int | None = None) -> str:
    col = QtGui.QColor(c)
    if alpha is not None:
        col.setAlpha(alpha)
    return f"rgba({col.red()},{col.green()},{col.blue()},{col.alpha()})"


class _HeroPreview(QtWidgets.QWidget):
    """欢迎页的灵动岛 / Dock 概念预览，纯绘制不依赖真实窗口。"""

    def __init__(self, c: dict, parent=None):
        super().__init__(parent)
        self.C = c
        self.setFixedHeight(156)
        self.setAttribute(Qt.WidgetAttribute.WA_TransparentForMouseEvents, True)

    def paintEvent(self, e):
        p = QtGui.QPainter(self)
        p.setRenderHint(QtGui.QPainter.RenderHint.Antialiasing)
        w, h = self.width(), self.height()
        C = self.C
        # 背景卡片
        r = QtCore.QRectF(0.5, 0.5, w - 1, h - 1)
        p.setPen(QtGui.QPen(QtGui.QColor(C.get("border", "#3a3a3c")), 1))
        p.setBrush(QtGui.QColor(C.get("card", "#1c1c1e")))
        p.drawRoundedRect(r, 18, 18)

        # 柔和壁纸
        g = QtGui.QLinearGradient(0, 0, w, h)
        g.setColorAt(0.0, QtGui.QColor(38, 94, 190, 90))
        g.setColorAt(0.55, QtGui.QColor(28, 31, 46, 130))
        g.setColorAt(1.0, QtGui.QColor(122, 65, 170, 80))
        p.setPen(Qt.PenStyle.NoPen)
        p.setBrush(g)
        p.drawRoundedRect(r.adjusted(1, 1, -1, -1), 17, 17)

        accent = QtGui.QColor(C.get("accent", "#3b82f6"))

        # 顶部灵动岛
        iw = min(320, w - 80)
        ir = QtCore.QRectF((w - iw) / 2, 18, iw, 38)
        p.setBrush(QtGui.QColor(8, 9, 12, 235))
        p.setPen(QtGui.QPen(QtGui.QColor(255, 255, 255, 28), 1))
        p.drawRoundedRect(ir, 19, 19)
        p.setPen(QtGui.QColor(245, 247, 252))
        p.setFont(ui_font(12.5, W.DemiBold, num=True))
        p.drawText(QtCore.QRectF(ir.x() + 18, ir.y(), 70, ir.height()), Qt.AlignmentFlag.AlignVCenter, "15:17")
        p.setPen(QtGui.QColor(255, 255, 255, 190))
        p.setFont(ui_font(11.5))
        p.drawText(QtCore.QRectF(ir.x() + 92, ir.y(), 100, ir.height()), Qt.AlignmentFlag.AlignVCenter, "☀ 7°  电量 66%")
        p.setPen(QtGui.QColor("#34c759"))
        p.setBrush(QtGui.QColor("#34c759"))
        p.setFont(ui_font(11, W.DemiBold, num=True))
        p.drawText(QtCore.QRectF(ir.right() - 76, ir.y(), 56, ir.height()),
                   Qt.AlignmentFlag.AlignVCenter | Qt.AlignmentFlag.AlignRight, "● 专注 18:42")

        # 中部说明
        p.setFont(ui_font(12, W.Medium))
        p.setPen(QtGui.QColor(230, 235, 248, 210))
        p.drawText(QtCore.QRectF(24, 68, w - 48, 22), Qt.AlignmentFlag.AlignCenter,
                   "平时安静贴在屏幕边缘，需要时再展开")

        # 底部 Dock
        dw = min(420, w - 110)
        dr = QtCore.QRectF((w - dw) / 2, 88, dw, 36)
        p.setPen(QtGui.QPen(QtGui.QColor(255, 255, 255, 38), 1))
        p.setBrush(QtGui.QColor(30, 34, 48, 165))
        p.drawRoundedRect(dr, 13, 13)
        colors = ["#ff9f0a", "#5e5ce6", "#30d158", "#64d2ff", "#bf5af2", "#ff375f"]
        n = len(colors)
        step = (dw - 36) / n
        for i, col in enumerate(colors):
            size = 23
            cx = dr.x() + 18 + step * i + (step - size) / 2
            cy = dr.y() + (dr.height() - size) / 2
            p.setPen(Qt.PenStyle.NoPen)
            p.setBrush(QtGui.QColor(col))
            p.drawRoundedRect(QtCore.QRectF(cx, cy, size, size), 8, 8)
        p.setPen(QtGui.QColor(accent.red(), accent.green(), accent.blue(), 135))
        p.setFont(ui_font(10.5, W.Medium))
        p.drawText(QtCore.QRectF(20, 130, w - 40, 18), Qt.AlignmentFlag.AlignCenter, "桌面 Dock · 常用应用随手可达")


class _ChoiceCard(QtWidgets.QFrame):
    """可点击的选项卡片：标题 + 说明 + 选中态。"""

    clicked = QtCore.Signal(str)

    def __init__(self, value: str, title: str, desc: str, C: dict, glyph: str | None = None,
                 swatch: tuple[str, ...] | None = None, parent=None):
        super().__init__(parent)
        self.value = value
        self.C = C
        self.setObjectName("choiceCard")
        self._selected = False
        self.setCursor(Qt.CursorShape.PointingHandCursor)
        self.setMinimumHeight(64)
        self.setProperty("selected", False)
        lay = QtWidgets.QHBoxLayout(self)
        lay.setContentsMargins(12, 10, 12, 10)
        lay.setSpacing(10)
        self.mark = QtWidgets.QLabel("")
        self.mark.setFixedSize(18, 18)
        self.mark.setAlignment(Qt.AlignmentFlag.AlignCenter)
        self.mark.setFont(ui_font(11, W.Bold))
        self.mark.setStyleSheet("background:transparent")
        self.lead: QtWidgets.QWidget | None = None
        if swatch:
            self.lead = _Swatch(swatch)
        elif glyph:
            gl = QtWidgets.QLabel(glyph)
            gl.setFixedSize(28, 28)
            gl.setAlignment(Qt.AlignmentFlag.AlignCenter)
            gl.setFont(_icon_font(17))
            gl.setStyleSheet(f"color:{C.get('text1', '#fff')};background:transparent")
            self.lead = gl
        if self.lead is not None:
            lay.addWidget(self.lead, 0, Qt.AlignmentFlag.AlignVCenter)
        col = QtWidgets.QVBoxLayout()
        col.setContentsMargins(0, 0, 0, 0)
        col.setSpacing(2)
        self.title = QtWidgets.QLabel(title)
        self.title.setFont(ui_font(13, W.DemiBold))
        self.desc = QtWidgets.QLabel(desc)
        self.desc.setFont(ui_font(10.5))
        self.desc.setWordWrap(True)
        col.addWidget(self.title)
        col.addWidget(self.desc)
        lay.addLayout(col, 1)
        lay.addWidget(self.mark, 0, Qt.AlignmentFlag.AlignTop)
        self._style()

    def set_selected(self, on: bool):
        self._selected = bool(on)
        self.setProperty("selected", bool(on))
        self._style()

    def is_selected(self) -> bool:
        return bool(self._selected)

    def _style(self):
        C = self.C
        if self._selected:
            bg = _qss_bg(C.get("accent", "#3b82f6"), 28)
            border = QtGui.QColor(C.get("accent", "#3b82f6"))
            self.mark.setText("✓")
            self.mark.setStyleSheet(
                f"background:{C.get('accent', '#3b82f6')};color:{C.get('on_accent', '#fff')};"
                f"border-radius:9px;font-weight:700")
        else:
            bg = C.get("card", "#1c1c1e")
            border = QtGui.QColor(C.get("border", "#3a3a3c"))
            self.mark.setText("")
            self.mark.setStyleSheet("background:transparent")
        self.setStyleSheet(
            f"QFrame#choiceCard{{background:{bg};border:1px solid {border.name()};border-radius:12px}}"
            f"QLabel{{background:transparent;color:{C.get('text1', '#fff')}}}"
        )
        self.title.setStyleSheet(f"color:{C.get('text1', '#fff')};background:transparent")
        self.desc.setStyleSheet(f"color:{C.get('text2', '#aaa')};background:transparent")
        if self.lead is not None and isinstance(self.lead, _Swatch):
            self.lead.selection = self._selected

    def mouseReleaseEvent(self, e):
        if e.button() == Qt.MouseButton.LeftButton and self.rect().contains(e.position().toPoint()):
            self.clicked.emit(self.value)
        super().mouseReleaseEvent(e)


class _Swatch(QtWidgets.QWidget):
    def __init__(self, colors: tuple[str, ...], parent=None):
        super().__init__(parent)
        self.colors = colors
        self.selection = False
        self.setFixedSize(28, 28)

    def paintEvent(self, e):
        p = QtGui.QPainter(self)
        p.setRenderHint(QtGui.QPainter.RenderHint.Antialiasing)
        for i, c in enumerate(self.colors[:3]):
            p.setPen(QPen := QtGui.QPen(QtGui.QColor(0, 0, 0, 60), 1))
            p.setBrush(QtGui.QColor(c))
            p.drawEllipse(QtCore.QPointF(10 + i * 4, 14 - i * 2), 7, 7)


class _Dots(QtWidgets.QWidget):
    def __init__(self, total: int, C: dict, parent=None):
        super().__init__(parent)
        self.total = total
        self.pos = 0
        self.C = C
        self.setFixedSize(total * 20, 12)

    def set_pos(self, i: int):
        self.pos = i
        self.update()

    def paintEvent(self, e):
        p = QtGui.QPainter(self)
        p.setRenderHint(QtGui.QPainter.RenderHint.Antialiasing)
        for i in range(self.total):
            p.setPen(Qt.PenStyle.NoPen)
            if i == self.pos:
                p.setBrush(QtGui.QColor(self.C.get("accent", "#3b82f6")))
                p.drawRoundedRect(QtCore.QRectF(i * 20, 3, 16, 6), 3, 3)
            else:
                p.setBrush(QtGui.QColor(self.C.get("border", "#3a3a3c")))
                p.drawEllipse(QtCore.QPointF(i * 20 + 5, 6), 3, 3)


class _GuideCard(QtWidgets.QFrame):
    def __init__(self, glyph: str, title: str, desc: str, C: dict, parent=None):
        super().__init__(parent)
        self.setObjectName("guideCard")
        self.setSizePolicy(QtWidgets.QSizePolicy.Policy.Expanding, QtWidgets.QSizePolicy.Policy.Fixed)
        self.setStyleSheet(
            f"QFrame#guideCard{{background:{C.get('card', '#1c1c1e')};border:1px solid {C.get('border', '#3a3a3c')};"
            f"border-radius:12px}}")
        lay = QtWidgets.QHBoxLayout(self)
        lay.setContentsMargins(12, 11, 12, 11)
        lay.setSpacing(10)
        gl = QtWidgets.QLabel(glyph)
        gl.setFixedSize(30, 30)
        gl.setAlignment(Qt.AlignmentFlag.AlignCenter)
        gl.setFont(_icon_font(17))
        ac = QtGui.QColor(C.get("accent", "#3b82f6"))
        gl.setStyleSheet(
            f"background:rgba({ac.red()},{ac.green()},{ac.blue()},34);color:{C.get('accent', '#3b82f6')};"
            f"border-radius:9px")
        lay.addWidget(gl, 0, Qt.AlignmentFlag.AlignTop)
        col = QtWidgets.QVBoxLayout()
        col.setContentsMargins(0, 0, 0, 0)
        col.setSpacing(3)
        tl = QtWidgets.QLabel(title)
        tl.setFont(ui_font(12.5, W.DemiBold))
        tl.setStyleSheet(f"color:{C.get('text1', '#fff')};background:transparent")
        dl = QtWidgets.QLabel(desc)
        dl.setFont(ui_font(10.5))
        dl.setWordWrap(True)
        dl.setStyleSheet(f"color:{C.get('text2', '#aaa')};background:transparent")
        dl.setAlignment(Qt.AlignmentFlag.AlignLeft | Qt.AlignmentFlag.AlignTop)
        col.addWidget(tl)
        col.addWidget(dl)
        lay.addLayout(col, 1)


def _icon_font(px: int) -> QtGui.QFont:
    from .theme import ICON_FONT
    f = QtGui.QFont(ICON_FONT or "Segoe Fluent Icons")
    f.setPixelSize(px)
    return f


PAGE_DESC = {
    "launch": "一键打开常用应用、文件夹和网址",
    "focus": "番茄钟计时、待办联动与专注免打扰",
    "msg": "聚合 QQ / 微信 / 邮件通知，支持免打扰与合并",
    "stock": "自选行情、分时走势与涨跌提示",
    "weather": "实时天气、逐小时与未来几天预报",
    "ctl": "媒体控制、音量与快捷系统开关",
    "clip": "搜索并重新粘贴历史剪贴板内容",
    "trans": "文本 / 剪贴板翻译，也可开启实时字幕",
    "todo": "记录待办，并可从待办直接开始专注",
    "schedule": "管理日程，临近时在灵动岛提醒",
    "perf": "查看 CPU、内存等性能状态",
    "usage": "查看应用使用时长统计",
}


class OnboardingDialog(QtWidgets.QDialog):
    TOTAL_STEPS = 4

    def __init__(self, ctx, cb: dict, parent=None):
        super().__init__(parent)
        self.ctx = ctx
        self.cb = cb or {}
        self.C = settings_palette()
        self.step = 0
        self._edge = str(cfg.get("island.edge", "top") or "top")
        self._theme = str(cfg.get("island.theme", "auto") or "auto")
        self._auto0 = False
        try:
            fn = self.cb.get("autostart_enabled")
            self._auto0 = bool(fn() if callable(fn) else fn)
        except Exception:  # noqa: BLE001
            self._auto0 = False

        self.setWindowTitle("欢迎使用 灵动moss")
        self.setWindowFlag(Qt.WindowType.WindowContextHelpButtonHint, False)
        # 首次引导需要明确可见：置顶显示，完成后关闭不影响其他窗口
        self.setWindowFlag(Qt.WindowType.WindowStaysOnTopHint, True)
        self.setFixedSize(700, 540)

        root = QtWidgets.QVBoxLayout(self)
        root.setContentsMargins(30, 24, 30, 22)
        root.setSpacing(14)

        # ---------- 顶部品牌栏 ----------
        head = QtWidgets.QHBoxLayout()
        head.setSpacing(10)
        logo = QtWidgets.QLabel()
        logo.setFixedSize(34, 34)
        logo.setAlignment(Qt.AlignmentFlag.AlignCenter)
        logo.setPixmap(app_icon().pixmap(34, 34))
        logo.setStyleSheet("background:transparent")
        head.addWidget(logo)
        brand_col = QtWidgets.QVBoxLayout()
        brand_col.setContentsMargins(0, 0, 0, 0)
        brand_col.setSpacing(0)
        brand = QtWidgets.QLabel("灵动moss")
        brand.setFont(ui_font(14, W.DemiBold))
        brand.setStyleSheet(f"color:{self.C.get('text1', '#fff')};background:transparent")
        brand_sub = QtWidgets.QLabel("轻量、安静的桌面效率伙伴")
        brand_sub.setFont(ui_font(10.5))
        brand_sub.setStyleSheet(f"color:{self.C.get('text3', '#888')};background:transparent")
        brand_col.addWidget(brand)
        brand_col.addWidget(brand_sub)
        head.addLayout(brand_col)
        head.addStretch(1)
        self.dots = _Dots(self.TOTAL_STEPS, self.C)
        head.addWidget(self.dots)
        self.step_lbl = QtWidgets.QLabel(f"1 / {self.TOTAL_STEPS}")
        self.step_lbl.setFont(ui_font(11, W.Medium, num=True))
        self.step_lbl.setStyleSheet(f"color:{self.C.get('text3', '#888')};background:transparent")
        head.addWidget(self.step_lbl)
        skip = QtWidgets.QPushButton("跳过引导")
        skip.setCursor(Qt.CursorShape.PointingHandCursor)
        skip.setFlat(True)
        skip.setStyleSheet(
            f"QPushButton{{background:transparent;color:{self.C.get('text2', '#aaa')};border:none;"
            f"padding:4px 8px;font-size:12px}}QPushButton:hover{{color:{self.C.get('text1', '#fff')}}}")
        skip.clicked.connect(self._skip)
        head.addWidget(skip)
        root.addLayout(head)

        # ---------- 页面容器 ----------
        self.stack = QtWidgets.QStackedWidget()
        self.stack.setStyleSheet("background:transparent")
        self.stack.addWidget(self._build_welcome())
        self.stack.addWidget(self._build_appearance())
        self.stack.addWidget(self._build_dock())
        self.stack.addWidget(self._build_guide())
        root.addWidget(self.stack, 1)

        # ---------- 底部操作栏 ----------
        foot = QtWidgets.QHBoxLayout()
        foot.setSpacing(10)
        self.btn_prev = QtWidgets.QPushButton("上一步")
        self.btn_prev.setCursor(Qt.CursorShape.PointingHandCursor)
        self.btn_prev.setFixedHeight(36)
        self.btn_prev.setStyleSheet(
            f"QPushButton{{background:transparent;color:{self.C.get('text2', '#aaa')};"
            f"border:1px solid {self.C.get('border', '#3a3a3c')};border-radius:10px;padding:0 18px;font-size:13px}}"
            f"QPushButton:hover{{color:{self.C.get('text1', '#fff')}}}")
        self.btn_prev.clicked.connect(self._prev)
        foot.addWidget(self.btn_prev)
        self.foot_hint = QtWidgets.QLabel("之后可随时在设置中心修改这些选项")
        self.foot_hint.setFont(ui_font(10.5))
        self.foot_hint.setStyleSheet(f"color:{self.C.get('text3', '#888')};background:transparent")
        foot.addWidget(self.foot_hint)
        foot.addStretch(1)
        self.btn_next = QtWidgets.QPushButton("下一步")
        self.btn_next.setCursor(Qt.CursorShape.PointingHandCursor)
        self.btn_next.setFixedHeight(36)
        self.btn_next.setMinimumWidth(126)
        self.btn_next.setStyleSheet(
            f"QPushButton{{background:{self.C.get('accent', '#3b82f6')};color:{self.C.get('on_accent', '#fff')};"
            f"border:none;border-radius:10px;padding:0 20px;font-weight:600;font-size:13px}}"
            f"QPushButton:hover{{background:{self.C.get('accent_hover', self.C.get('accent', '#3b82f6'))}}}")
        self.btn_next.clicked.connect(self._next)
        foot.addWidget(self.btn_next)
        root.addLayout(foot)
        self._sync_nav()

    # ---------------- 页面构建 ----------------
    def _step_header(self, title: str, subtitle: str) -> QtWidgets.QVBoxLayout:
        box = QtWidgets.QVBoxLayout()
        box.setContentsMargins(0, 2, 0, 2)
        box.setSpacing(5)
        t = QtWidgets.QLabel(title)
        t.setFont(ui_font(22, W.Bold))
        t.setStyleSheet(f"color:{self.C.get('text1', '#fff')};background:transparent")
        s = QtWidgets.QLabel(subtitle)
        s.setFont(ui_font(12))
        s.setWordWrap(True)
        s.setStyleSheet(f"color:{self.C.get('text2', '#aaa')};background:transparent")
        box.addWidget(t)
        box.addWidget(s)
        return box

    def _section(self, title: str) -> QtWidgets.QLabel:
        l = QtWidgets.QLabel(title)
        l.setFont(ui_font(12, W.Medium))
        l.setStyleSheet(f"color:{self.C.get('text2', '#aaa')};background:transparent")
        return l

    def _build_welcome(self) -> QtWidgets.QWidget:
        w = QtWidgets.QWidget()
        w.setStyleSheet("background:transparent")
        lay = QtWidgets.QVBoxLayout(w)
        lay.setContentsMargins(0, 4, 0, 0)
        lay.setSpacing(12)
        lay.addLayout(self._step_header(
            "把常用工具，收进一只灵动的岛",
            "灵动moss 把时间天气、媒体控制、专注、翻译、待办等高频功能，放到屏幕边缘一只随时展开的小岛上。"))
        lay.addWidget(_HeroPreview(self.C))
        chips = QtWidgets.QHBoxLayout()
        chips.setSpacing(10)
        for title, sub in [
            ("收起态", "不挡屏幕，重要信息一眼可见"),
            ("展开即用", "不切窗口，常用操作一步完成"),
            ("桌面 Dock", "常用应用和文件，随手启动"),
        ]:
            card = QtWidgets.QFrame()
            card.setObjectName("miniCard")
            card.setStyleSheet(
                f"QFrame#miniCard{{background:{self.C.get('card', '#1c1c1e')};border:1px solid {self.C.get('border', '#3a3a3c')};"
                f"border-radius:12px}}")
            cl = QtWidgets.QVBoxLayout(card)
            cl.setContentsMargins(12, 10, 12, 10)
            cl.setSpacing(3)
            tl = QtWidgets.QLabel(title)
            tl.setFont(ui_font(12.5, W.DemiBold))
            tl.setStyleSheet(f"color:{self.C.get('text1', '#fff')};background:transparent")
            sl = QtWidgets.QLabel(sub)
            sl.setFont(ui_font(10.5))
            sl.setWordWrap(True)
            sl.setStyleSheet(f"color:{self.C.get('text2', '#aaa')};background:transparent")
            cl.addWidget(tl)
            cl.addWidget(sl)
            chips.addWidget(card, 1)
        lay.addLayout(chips)
        tip = QtWidgets.QLabel("接下来用 4 个小步骤完成基础选择；不想设置也没关系，可以直接跳过。")
        tip.setFont(ui_font(11))
        tip.setStyleSheet(f"color:{self.C.get('text3', '#888')};background:transparent")
        lay.addWidget(tip)
        lay.addStretch(1)
        return w

    def _build_appearance(self) -> QtWidgets.QWidget:
        w = QtWidgets.QWidget()
        w.setStyleSheet("background:transparent")
        lay = QtWidgets.QVBoxLayout(w)
        lay.setContentsMargins(0, 4, 0, 0)
        lay.setSpacing(12)
        lay.addLayout(self._step_header(
            "先把它放在顺手的位置",
            "位置和主题都可以随时在设置里修改，也可以直接拖动灵动岛换边。"))

        lay.addWidget(self._section("灵动岛停靠位置"))
        row = QtWidgets.QHBoxLayout()
        row.setSpacing(8)
        self._edge_cards: dict[str, _ChoiceCard] = {}
        pos_meta = [
            ("top", "顶部", "居中贴顶，不挡内容"),
            ("bottom", "底部", "贴近任务栏上方"),
            ("left", "左侧", "贴左边缘竖直停靠"),
            ("right", "右侧", "贴右边缘竖直停靠"),
        ]
        for key, title, desc in pos_meta:
            card = _ChoiceCard(key, title, desc, self.C)
            card.clicked.connect(self._set_edge)
            self._edge_cards[key] = card
            row.addWidget(card, 1)
        lay.addLayout(row)

        lay.addWidget(self._section("外观主题"))
        trow = QtWidgets.QHBoxLayout()
        trow.setSpacing(8)
        self._theme_cards: dict[str, _ChoiceCard] = {}
        theme_meta = [
            ("auto", "跟随系统", "随 Windows 深色 / 浅色自动切换", ("#2b2d31", "#f2f2f7")),
            ("dark", "深色", "深色玻璃质感，适合夜间与暗色桌面", ("#111318", "#2c2f36")),
            ("light", "浅色", "明亮清爽，适合浅色壁纸与白天使用", ("#f5f6fa", "#cfd5e2")),
        ]
        for key, title, desc, sw in theme_meta:
            card = _ChoiceCard(key, title, desc, self.C, swatch=sw)
            card.clicked.connect(self._set_theme)
            self._theme_cards[key] = card
            trow.addWidget(card, 1)
        lay.addLayout(trow)
        self._sync_appearance_cards()
        tip = QtWidgets.QFrame()
        tip.setObjectName("tipCard")
        tip.setStyleSheet(
            f"QFrame#tipCard{{background:{_qss_bg(self.C.get('accent', '#3b82f6'), 20)};"
            f"border:1px solid {_qss_bg(self.C.get('accent', '#3b82f6'), 55)};border-radius:12px}}")
        th = QtWidgets.QHBoxLayout(tip)
        th.setContentsMargins(13, 10, 13, 10)
        th.setSpacing(10)
        tl = QtWidgets.QLabel("推荐")
        tl.setFont(ui_font(12, W.DemiBold))
        tl.setStyleSheet(f"color:{self.C.get('accent', '#3b82f6')};background:transparent")
        tv = QtWidgets.QLabel("不确定选哪个？先用「顶部 + 跟随系统」。之后可在设置里修改，也可以直接拖动灵动岛换边。")
        tv.setFont(ui_font(11.5))
        tv.setWordWrap(True)
        tv.setStyleSheet(f"color:{self.C.get('text2', '#aaa')};background:transparent")
        th.addWidget(tl, 0, Qt.AlignmentFlag.AlignTop)
        th.addWidget(tv, 1)
        lay.addWidget(tip)
        lay.addStretch(1)
        return w

    def _build_dock(self) -> QtWidgets.QWidget:
        w = QtWidgets.QWidget()
        w.setStyleSheet("background:transparent")
        lay = QtWidgets.QVBoxLayout(w)
        lay.setContentsMargins(0, 4, 0, 0)
        lay.setSpacing(12)
        lay.addLayout(self._step_header(
            "选择桌面搭配",
            "Dock 栏与灵动岛互不遮挡，展开灵动岛时 Dock 会自动让位；开机启动也可以随时在设置里开关。"))

        dock_on = bool(cfg.get("dock.enabled", True))
        self.sw_dock = _ToggleRow(
            G.APPS, "启用桌面 Dock 栏",
            "在屏幕边缘停靠一条应用栏，支持拖入应用、文件夹和文件；自动隐藏、布局导入导出都可在设置中调整。",
            dock_on, self.C)
        lay.addWidget(self.sw_dock)
        self.sw_auto = _ToggleRow(
            G.POWER, "开机自动启动 灵动moss",
            "登录 Windows 后自动运行，不需要时可以从托盘菜单退出。",
            self._auto0, self.C)
        lay.addWidget(self.sw_auto)
        tip = QtWidgets.QFrame()
        tip.setObjectName("tipCard")
        tip.setStyleSheet(
            f"QFrame#tipCard{{background:{_qss_bg(self.C.get('accent', '#3b82f6'), 20)};"
            f"border:1px solid {_qss_bg(self.C.get('accent', '#3b82f6'), 55)};border-radius:12px}}")
        th = QtWidgets.QHBoxLayout(tip)
        th.setContentsMargins(13, 11, 13, 11)
        th.setSpacing(10)
        tl = QtWidgets.QLabel("小提示")
        tl.setFont(ui_font(12, W.DemiBold))
        tl.setStyleSheet(f"color:{self.C.get('accent', '#3b82f6')};background:transparent")
        tv = QtWidgets.QLabel("先空着也能正常使用。以后打开设置 → Dock 栏，就可以添加应用、调整图标大小和自动隐藏。")
        tv.setFont(ui_font(11.5))
        tv.setWordWrap(True)
        tv.setStyleSheet(f"color:{self.C.get('text2', '#aaa')};background:transparent")
        th.addWidget(tl, 0, Qt.AlignmentFlag.AlignTop)
        th.addWidget(tv, 1)
        lay.addWidget(tip)
        lay.addStretch(1)
        return w

    def _build_guide(self) -> QtWidgets.QWidget:
        w = QtWidgets.QWidget()
        w.setStyleSheet("background:transparent")
        lay = QtWidgets.QVBoxLayout(w)
        lay.setContentsMargins(0, 4, 0, 0)
        lay.setSpacing(10)
        lay.addLayout(self._step_header(
            "一分钟了解怎么用",
            "记住下面几个入口就够了，更多细节可以在设置页和悬停提示里看到。"))
        hk = cfg.get("hotkeys") or {}
        toggle = hk.get("toggle", "Ctrl+Alt+I")
        trans = hk.get("translate", "Ctrl+Alt+J")
        clip = hk.get("clipboard", "Ctrl+Alt+V")
        guides = [
            (G.CLOCK, "收起态", "贴在屏幕边缘显示时间、天气、媒体、专注或实时字幕；重要通知会短暂浮现，结束后自动恢复。"),
            (G.HOME, "展开主页", "鼠标悬停或点击灵动岛即可展开，这里有媒体控制、快捷开关和常用功能页面入口。"),
            (G.SLIDERS, "导航与顺序", "顶部图标切页；在导航栏右键可以调整页面顺序或恢复默认，不会打乱已保存配置。"),
            (G.APPS, "桌面 Dock", "把常用应用、文件夹或文件拖进来即可添加；支持拖动排序、自动隐藏和布局导入导出。"),
            (G.KEYBOARD, "全局热键", f"{toggle} 展开/收起 · {trans} 翻译剪贴板 · {clip} 剪贴板历史（冲突时可在设置更换）。"),
            (G.GEAR, "设置与诊断", "双击托盘图标打开设置；支持分类查找、恢复本页默认值，开发与诊断页可复制脱敏状态信息。"),
        ]
        grid = QtWidgets.QGridLayout()
        grid.setHorizontalSpacing(8)
        grid.setVerticalSpacing(8)
        for i, (glyph, title, desc) in enumerate(guides):
            grid.addWidget(_GuideCard(glyph, title, desc, self.C), i // 2, i % 2)
        lay.addLayout(grid)
        lay.addSpacing(4)
        done = QtWidgets.QLabel("准备好后点右下角「完成并开始使用」。以上选择之后都可以在设置里更改。")
        done.setFont(ui_font(11))
        done.setStyleSheet(f"color:{self.C.get('text3', '#888')};background:transparent")
        lay.addWidget(done)
        lay.addStretch(1)
        return w

    # ---------------- 选项逻辑 ----------------
    def _set_edge(self, value: str):
        self._edge = value
        self._sync_appearance_cards()

    def _set_theme(self, value: str):
        self._theme = value
        self._sync_appearance_cards()
        try:
            apply_mode(value)
        except Exception:  # noqa: BLE001
            pass

    def _sync_appearance_cards(self):
        for k, card in self._edge_cards.items():
            card.set_selected(k == self._edge)
        for k, card in getattr(self, "_theme_cards", {}).items():
            card.set_selected(k == self._theme)

    # ---------------- 步骤控制 ----------------
    def _sync_nav(self):
        self.stack.setCurrentIndex(self.step)
        self.dots.set_pos(self.step)
        self.step_lbl.setText(f"{self.step + 1} / {self.TOTAL_STEPS}")
        self.btn_prev.setVisible(self.step > 0)
        last = self.step == self.TOTAL_STEPS - 1
        self.btn_next.setText("完成并开始使用" if last else "下一步")
        self.btn_next.setMinimumWidth(150 if last else 126)
        self.foot_hint.setText("准备好开始使用啦" if last else "之后可随时在设置中心修改这些选项")

    def _prev(self):
        if self.step > 0:
            self.step -= 1
            self._sync_nav()

    def _next(self):
        if self.step < self.TOTAL_STEPS - 1:
            self.step += 1
            self._sync_nav()
        else:
            self._finish()

    def keyPressEvent(self, e):
        if e.key() == Qt.Key.Key_Escape:
            self._skip()
            return
        if e.key() in (Qt.Key.Key_Return, Qt.Key.Key_Enter):
            self._next()
            return
        super().keyPressEvent(e)

    def paintEvent(self, e):
        p = QtGui.QPainter(self)
        p.setRenderHint(QtGui.QPainter.RenderHint.Antialiasing)
        r = self.rect()
        C = self.C
        g = QtGui.QLinearGradient(0, 0, r.width(), r.height())
        g.setColorAt(0.0, QtGui.QColor(C.get("content", "#17181c")))
        g.setColorAt(0.55, QtGui.QColor(C.get("content", "#17181c")))
        c2 = QtGui.QColor(C.get("accent", "#3b82f6"))
        c2.setAlpha(30)
        g.setColorAt(1.0, QtGui.QColor(C.get("card", "#22242b")))
        p.fillRect(r, g)
        # 右上角柔和强调色光晕
        glow = QtGui.QRadialGradient(r.width() - 40, -40, 280)
        c = QtGui.QColor(C.get("accent", "#3b82f6"))
        c.setAlpha(52)
        glow.setColorAt(0.0, c)
        c2 = QtGui.QColor(C.get("accent", "#3b82f6"))
        c2.setAlpha(0)
        glow.setColorAt(1.0, c2)
        p.fillRect(r, glow)

    # ---------------- 持久化 ----------------
    def _persist(self):
        edge = self._edge or "top"
        theme = self._theme or "auto"
        cfg.set("island.edge", edge, save=False)
        cfg.set("island.theme", theme, save=False)
        cfg.set("dock.enabled", bool(self.sw_dock.isChecked()), save=False)
        cfg.set("ui.onboarded", True)
        cfg.save()
        try:
            apply_mode(theme)
        except Exception:  # noqa: BLE001
            pass
        try:
            fn = self.cb.get("set_autostart")
            if callable(fn) and bool(self.sw_auto.isChecked()) != bool(self._auto0):
                fn(bool(self.sw_auto.isChecked()))
        except Exception:  # noqa: BLE001
            pass
        isl = getattr(self.ctx, "island", None)
        try:
            if isl is not None and hasattr(isl, "set_placement"):
                isl.set_placement(edge=edge)
        except Exception:  # noqa: BLE001
            pass
        dock = getattr(self.ctx, "dock", None)
        try:
            if dock is not None:
                if bool(self.sw_dock.isChecked()):
                    dock.show()
                    dock.apply_window_mode()
                else:
                    dock.hide()
                if hasattr(dock, "rebuild"):
                    dock.rebuild()
        except Exception:  # noqa: BLE001
            pass
        self.accept()

    def _skip(self):
        cfg.set("ui.onboarded", True)
        cfg.save()
        self.accept()

    def _finish(self):
        self._persist()


class _ToggleRow(QtWidgets.QFrame):
    """带图标 / 标题 / 说明 / 开关的设置行卡片。"""

    def __init__(self, glyph: str, title: str, desc: str, checked: bool, C: dict, parent=None):
        super().__init__(parent)
        self.C = C
        self.setObjectName("toggleCard")
        self.setStyleSheet(
            f"QFrame#toggleCard{{background:{C.get('card', '#1c1c1e')};border:1px solid {C.get('border', '#3a3a3c')};"
            f"border-radius:13px}}")
        lay = QtWidgets.QHBoxLayout(self)
        lay.setContentsMargins(14, 14, 14, 14)
        lay.setSpacing(12)
        gl = QtWidgets.QLabel(glyph)
        gl.setFixedSize(34, 34)
        gl.setAlignment(Qt.AlignmentFlag.AlignCenter)
        gl.setFont(_icon_font(18))
        ac = QtGui.QColor(C.get("accent", "#3b82f6"))
        gl.setStyleSheet(
            f"background:rgba({ac.red()},{ac.green()},{ac.blue()},34);color:{C.get('accent', '#3b82f6')};"
            f"border-radius:10px")
        lay.addWidget(gl, 0, Qt.AlignmentFlag.AlignTop)
        col = QtWidgets.QVBoxLayout()
        col.setContentsMargins(0, 0, 0, 0)
        col.setSpacing(4)
        tl = QtWidgets.QLabel(title)
        tl.setFont(ui_font(13.5, W.DemiBold))
        tl.setStyleSheet(f"color:{C.get('text1', '#fff')};background:transparent")
        dl = QtWidgets.QLabel(desc)
        dl.setFont(ui_font(11))
        dl.setWordWrap(True)
        dl.setStyleSheet(f"color:{C.get('text2', '#aaa')};background:transparent")
        col.addWidget(tl)
        col.addWidget(dl)
        lay.addLayout(col, 1)
        from .settings import ToggleSwitch
        self.switch = ToggleSwitch(checked)
        lay.addWidget(self.switch, 0, Qt.AlignmentFlag.AlignVCenter)

    def isChecked(self) -> bool:
        return bool(self.switch.isChecked())


def maybe_show_onboarding(app, ctx, cb: dict):
    """在 app 启动后调用；仅在全新安装 / ui.onboarded=False 时显示，不阻塞主窗口。"""
    if bool(cfg.get("ui.onboarded", True)):
        return None
    dlg = OnboardingDialog(ctx, cb)
    dlg.setModal(False)
    dlg.show()
    dlg.raise_()
    dlg.activateWindow()
    try:
        app._onboarding_dialog = dlg
    except Exception:  # noqa: BLE001
        pass
    return dlg
