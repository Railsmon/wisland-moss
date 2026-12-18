# -*- coding: utf-8 -*-
"""顶部导航：透明顶栏 + 图标组。

- 标签没有背景色和分割线，图标/文字直接落在玻璃上；
- 当前项展开显示文字，并加半透明白色圆角底；其余只留图标；
- 切换时每项宽度都由弹簧驱动（欠阻尼 -> 弹性缓动），底块跟着宽度一起流动；
- 长按空白处 -> drag_requested，用来拖动整个灵动岛。
"""
from __future__ import annotations

import time

from PySide6 import QtCore, QtGui, QtWidgets

from .anim import Spring, clamp
from .theme import W, icon_font, theme, ui_font
from .widgets import IconButton, painter
from ..core.config import DATA_DIR, cfg

Qt = QtCore.Qt

ICON_DIR = DATA_DIR / "icons"
_IMG_CACHE: dict[str, tuple[float, QtGui.QPixmap]] = {}

ICON_W = 29.0
GAP = 10.0
LONG_PRESS_MS = 380


class NavBar(QtWidgets.QWidget):
    changed = QtCore.Signal(str)
    drag_requested = QtCore.Signal(QtCore.QPoint)
    order_changed = QtCore.Signal(list)     # 拖放调整顺序后发出新的 key 列表
    reset_requested = QtCore.Signal()       # 右键菜单里的“恢复默认顺序”
    hint_requested = QtCore.Signal(str)     # 悬停某个图标时给出功能名提示（"" = 收起提示）

    def __init__(self, items: list[tuple[str, str, str]], parent=None, height: int = 36):
        super().__init__(parent)
        self.setFixedHeight(height)
        self.setMouseTracking(True)
        self.font_ = ui_font(12.5, W.DemiBold)
        self.anchor_fn = None          # 返回第一个标签（主页）中心应对齐的 x（导航栏坐标），None = 整组居中
        self.badges: dict[str, int] = {}
        self.edit_mode = False         # 右键开启的“调整栏位顺序”模式
        self._drag_from = -1
        self._press_i = -1
        self._long_reorder = False
        self._pos_x: dict[str, Spring] = {}      # 重排时：key -> x 偏移弹簧，丝滑过渡
        self.set_items(items, items[0][0])
        self._press_pos: QtCore.QPoint | None = None
        self._lp = QtCore.QTimer(self, singleShot=True, interval=LONG_PRESS_MS, timeout=self._long_press)
        self._t = QtCore.QTimer(self, interval=16, timeout=self._tick)
        self._poll_t = QtCore.QTimer(self, interval=45, timeout=self._poll_cursor)
        self._last = time.perf_counter()
        theme.changed.connect(self.update)

        # 右侧按钮（不属于图标组）
        self.extra = QtWidgets.QHBoxLayout()
        self.right_buttons: list[IconButton] = []

    def add_right_button(self, glyph: str, tip: str, cb) -> IconButton:
        b = IconButton(glyph, 30, 13, tip, self)
        b.clicked.connect(cb)
        self.right_buttons.append(b)
        self._place_right()
        return b

    def resizeEvent(self, e):
        self._place_right()

    def _place_right(self):
        x = self.width()
        for b in reversed(self.right_buttons):
            x -= b.width()
            b.move(x, (self.height() - b.height()) // 2)
            x -= 2

    # --- 状态 ---
    def keys(self) -> list[str]:
        return [k for k, _, _ in self.items]

    def set_items(self, items, current):
        # 记住每个标签当前的视觉 X（含进行中的偏移弹簧），重排时丝滑衔接
        old_x: dict[str, float] = {}
        try:
            for (k, _, _), r in zip(self.items, self._rects()):
                sp = self._pos_x.get(k)
                old_x[k] = r.x() + (sp.x if sp is not None else 0.0)
        except Exception:  # noqa: BLE001
            old_x = {}
        self.items = items
        self.index = self.keys().index(current)
        fm = QtGui.QFontMetrics(self.font_)
        self.full_w = [ICON_W + fm.horizontalAdvance(label) + 34 for _, _, label in items]
        self.w = [Spring(ICON_W, 260, 0.56, 0.05) for _ in items]
        self.hover = [Spring(0, 400, 1.0, 0.01) for _ in items]
        self.w[self.index].snap(self.full_w[self.index])
        self._hover_i = -1
        if old_x:
            new = self._rects()
            self._pos_x = {}
            any_moved = False
            for k, r in zip(self.keys(), new):
                if k in old_x and abs(old_x[k] - r.x()) > 0.5:
                    sp = Spring(old_x[k] - r.x(), 320, 0.78, 0.05)
                    sp.to(0.0)
                    self._pos_x[k] = sp
                    any_moved = True
            if any_moved:
                self._kick()
        else:
            self._pos_x = {}
        self.update()

    def set_current(self, key: str, emit: bool = False):
        keys = self.keys()
        if key not in keys:
            return
        i = keys.index(key)
        if i == self.index:
            return
        self.index = i
        for j, s in enumerate(self.w):
            s.to(self.full_w[j] if j == i else ICON_W)
        self._kick()
        if emit:
            self.changed.emit(key)

    def current(self) -> str:
        return self.items[self.index][0]

    def set_badge(self, key: str, n: int):
        if self.badges.get(key, 0) != n:
            self.badges[key] = n
            self.update()

    def _kick(self):
        if not self._t.isActive():
            self._last = time.perf_counter()
            self._t.start()

    def _tick(self):
        now = time.perf_counter()
        dt = min(0.05, now - self._last)
        self._last = now
        rest = True
        for s in self.w + self.hover:
            s.step(dt)
            rest = rest and s.rest
        for k in list(self._pos_x):
            sp = self._pos_x[k]
            sp.step(dt)
            if sp.rest and abs(sp.x) < 0.2:
                self._pos_x.pop(k, None)
            else:
                rest = False
        self.update()
        if rest:
            self._t.stop()

    def _rects(self) -> list[QtCore.QRectF]:
        """「主页」标签固定在播放器封面正上方；最后一个标签放在与之对称的位置，
        中间的标签按比例均分间距，整排左右居中。没有锚点时整组居中。"""
        widths = [max(ICON_W * 0.7, s.x) for s in self.w]
        n = len(widths)
        right = sum(b.width() + 2 for b in self.right_buttons)
        h = self.height()
        ax = None
        if self.anchor_fn is not None:
            try:
                ax = self.anchor_fn()
            except Exception:  # noqa: BLE001
                ax = None
        if ax is not None and n > 1:
            max_end = self.width() - right - 8
            left = ax - widths[0] / 2
            end = min(self.width() - ax + widths[-1] / 2, max_end)
            gap = (end - left - sum(widths)) / (n - 1)
            if gap < 4.0:
                gap = 4.0
                left = max(2.0, min(left, max_end - sum(widths) - gap * (n - 1)))
        else:
            gap = min(GAP, max(4.0, (self.width() - right - 12 - sum(widths)) / max(1, n - 1)))
            left = (self.width() - right - (sum(widths) + gap * (n - 1))) / 2
        x = max(2.0, left)
        out = []
        for w in widths:
            out.append(QtCore.QRectF(x, 2, w, h - 4))
            x += w + gap
        return out

    def _hit(self, pos: QtCore.QPointF) -> int:
        for i, r in enumerate(self._rects()):
            if r.contains(pos):
                return i
        return -1

    # --- 交互 ---
    def _set_hover(self, i: int):
        """统一处理悬停变化：高亮弹簧 + 光标 + 名称提示。"""
        if i == self._hover_i:
            return
        if self._hover_i >= 0:
            self.hover[self._hover_i].to(0)
        if i >= 0:
            self.hover[i].to(1)
        self._hover_i = i
        if not self.edit_mode:
            self.setCursor(Qt.CursorShape.PointingHandCursor if i >= 0 else Qt.CursorShape.ArrowCursor)
            self.hint_requested.emit(self.items[i][2] if i >= 0 else "")
        self._kick()

    def _poll_cursor(self):
        """程序化移动光标（SetCursorPos / 自动化脚本 / 触摸板驱动）不一定发 mouseMove，
        所以再按位置自己查一遍，避免高亮和名称提示"没反应"。"""
        local = self.mapFromGlobal(QtGui.QCursor.pos())
        i = self._hit(QtCore.QPointF(local)) if self.rect().contains(local) else -1
        self._set_hover(i)

    def showEvent(self, e):
        super().showEvent(e)
        self._poll_t.start()

    def hideEvent(self, e):
        super().hideEvent(e)
        self._poll_t.stop()

    def mouseMoveEvent(self, e):
        if self.edit_mode:
            i = self._hit(e.position())
            if self._drag_from >= 0 and i >= 0 and i != self._drag_from:
                self._swap(self._drag_from, i)
                self._drag_from = i
                return
            if i != self._hover_i:
                if self._hover_i >= 0:
                    self.hover[self._hover_i].to(0)
                if i >= 0:
                    self.hover[i].to(1)
                self._hover_i = i
                self._kick()
            return
        self._set_hover(self._hit(e.position()))
        if self._press_pos is not None and (e.position().toPoint() - self._press_pos).manhattanLength() > 4:
            self._lp.stop()
            if self._press_i < 0:
                # 空白处按住并移动 -> 立即拖动灵动岛；图标上的轻微移动不抢手势
                self._press_pos = None
                self.drag_requested.emit(QtGui.QCursor.pos())
            else:
                self._press_pos = None

    def leaveEvent(self, e):
        self._set_hover(-1)

    def mousePressEvent(self, e):
        if e.button() != Qt.MouseButton.LeftButton:
            return
        i = self._hit(e.position())
        if self.edit_mode:
            # 调整顺序模式：主页固定在最左，其余直接拖
            if i >= 0 and self.items[i][0] != "home":
                self._drag_from = i
                self.setCursor(Qt.CursorShape.ClosedHandCursor)
            return
        self._press_i = i
        self._press_pos = e.position().toPoint()
        self._lp.start()
        if i >= 0:
            self.set_current(self.items[i][0], emit=True)

    def mouseReleaseEvent(self, e):
        self._lp.stop()
        self._press_pos = None
        self._press_i = -1
        if self.edit_mode:
            was_long_press = self._long_reorder
            if self._drag_from >= 0:
                self._drag_from = -1
                self.order_changed.emit([k for k, _, _ in self.items])
            if was_long_press:
                # 左键长按进入的排序：松手即退出，避免普通点击后一直停在虚线编辑态
                self.set_edit_mode(False)
            else:
                self.setCursor(Qt.CursorShape.OpenHandCursor)
        self._long_reorder = False

    def contextMenuEvent(self, e):
        from .pages.system import styled_menu
        m = styled_menu(self)
        m.addAction("完成调整" if self.edit_mode else "调整栏位顺序").triggered.connect(
            lambda: self.set_edit_mode(not self.edit_mode))
        m.addAction("恢复默认顺序").triggered.connect(self.reset_requested.emit)
        m.popup(e.globalPos())

    def set_edit_mode(self, on: bool):
        self.edit_mode = bool(on)
        self._drag_from = -1
        self._press_pos = None
        self._press_i = -1
        self._long_reorder = False
        self._lp.stop()
        self.setCursor(Qt.CursorShape.OpenHandCursor if on else Qt.CursorShape.ArrowCursor)
        self.update()

    def _start_icon_reorder(self, index: int):
        if index < 0 or index >= len(self.items) or self.items[index][0] == "home":
            return
        self.set_edit_mode(True)
        self._long_reorder = True
        self._drag_from = index
        self.setCursor(Qt.CursorShape.ClosedHandCursor)
        self.update()

    def _swap(self, a: int, b: int):
        items = list(self.items)
        if not (0 <= a < len(items) and 0 <= b < len(items)):
            return
        if items[a][0] == "home" or items[b][0] == "home":
            return
        items[a], items[b] = items[b], items[a]
        current = self.current()
        self.set_items(items, current)
        self._kick()

    def _long_press(self):
        i = self._press_i
        if i >= 0:
            # 主页固定不可排序；长按主页仍可拖动整个灵动岛
            if i < len(self.items) and self.items[i][0] != "home":
                self._start_icon_reorder(i)
            else:
                self._press_i = -1
                self._press_pos = None
                self.drag_requested.emit(QtGui.QCursor.pos())
            return
        if self._press_pos is not None:
            self._press_pos = None
            self.drag_requested.emit(QtGui.QCursor.pos())

    def wheelEvent(self, e):
        if self.edit_mode:
            return
        d = -1 if e.angleDelta().y() > 0 else 1
        self.set_current(self.items[int(clamp(self.index + d, 0, len(self.items) - 1))][0], emit=True)

    # --- 图标绘制 ---
    def _icon_image(self, key: str) -> QtGui.QPixmap | None:
        """icon.glyphs 里存成 "img:文件名" 时，从 data\\icons 读用户自备图标（带缓存）。"""
        val = str((cfg.get("icon.glyphs") or {}).get(key) or "")
        if not val.startswith("img:"):
            return None
        path = ICON_DIR / val[4:]
        try:
            mtime = path.stat().st_mtime
        except Exception:  # noqa: BLE001
            return None
        hit = _IMG_CACHE.get(str(path))
        if hit and hit[0] == mtime:
            return hit[1]
        pm = QtGui.QPixmap(str(path))
        if pm.isNull():
            return None
        _IMG_CACHE[str(path)] = (mtime, pm)
        return pm

    def _draw_icon(self, p: QtGui.QPainter, key: str, glyph: str,
                   box: QtCore.QRectF, scale: float, color: QtGui.QColor):
        pm = self._icon_image(key)
        if pm is None:
            p.setPen(color)
            p.drawText(box, Qt.AlignmentFlag.AlignCenter, glyph)
            return
        px = int(round(box.height() * 0.86))
        px = max(10, min(px, 48))
        small = pm.scaled(px, px, Qt.AspectRatioMode.KeepAspectRatio,
                          Qt.TransformationMode.SmoothTransformation)
        tinted = QtGui.QPixmap(small.size())
        tinted.setDevicePixelRatio(small.devicePixelRatio())
        tinted.fill(Qt.GlobalColor.transparent)
        qp = QtGui.QPainter(tinted)
        qp.drawPixmap(0, 0, small)
        qp.setCompositionMode(QtGui.QPainter.CompositionMode.CompositionMode_SourceIn)
        qp.fillRect(tinted.rect(), color)
        qp.end()
        x = box.center().x() - tinted.width() / (2 * (tinted.devicePixelRatio() or 1))
        y = box.center().y() - tinted.height() / (2 * (tinted.devicePixelRatio() or 1))
        p.drawPixmap(QtCore.QPointF(x, y), tinted)

    # --- 绘制 ---
    def paintEvent(self, e):
        p = painter(self)
        rects = self._rects()

        def _shift(i: int, r: QtCore.QRectF) -> QtCore.QRectF:
            """重排动画：由弹簧驱动的平滑 X 偏移。"""
            sp = self._pos_x.get(self.items[i][0]) if self._pos_x else None
            if sp is None or abs(sp.x) < 0.1:
                return r
            return QtCore.QRectF(r.x() + sp.x, r.y(), r.width(), r.height())

        # 当前项底块：半透明白色圆角；自定义皮肤开了渐变就画渐变
        ar = _shift(self.index, rects[self.index])
        p.setPen(Qt.PenStyle.NoPen)
        p.setBrush(theme.pill_brush(ar))
        ar_rad = min(ar.height(), ar.width()) / 2
        p.drawRoundedRect(ar, ar_rad, ar_rad)
        try:
            icon_scale = float(cfg.get("icon.size") or 1.0)
        except Exception:  # noqa: BLE001
            icon_scale = 1.0
        icon_style = str(cfg.get("icon.style") or "none")
        glyphs = cfg.get("icon.glyphs") or {}
        for i, (key, glyph, label) in enumerate(self.items):
            r = _shift(i, rects[i])
            active = i == self.index
            # 悬停：极淡的圆
            if not active and self.hover[i].x > 0.01:
                c = theme.hover()
                c.setAlphaF(c.alphaF() * self.hover[i].x * 0.8)
                p.setPen(Qt.PenStyle.NoPen)     # 不重设的话会沿用上一项图标的文字色，画出一圈白描边
                p.setBrush(c)
                rad = min(r.height(), r.width()) / 2
                p.drawRoundedRect(r, rad, rad)
            # 图标底块（自定义皮肤里的“图标样式”）：圆形 / 药丸形浅底
            if not active and icon_style != "none":
                c = theme.hover()
                c.setAlphaF(min(1.0, c.alphaF() * 0.9))
                p.setPen(Qt.PenStyle.NoPen)
                p.setBrush(c)
                cx = r.x() + ICON_W / 2
                cy = r.y() + r.height() / 2
                d = 13.5 * icon_scale + 11
                if icon_style == "pill":
                    p.drawRoundedRect(QtCore.QRectF(cx - d / 2 - 3, cy - d / 2, d + 6, d), d / 2, d / 2)
                else:
                    p.drawEllipse(QtCore.QPointF(cx, cy), d / 2, d / 2)
            a = 1.0 if active else 0.55 + 0.4 * self.hover[i].x
            p.setFont(icon_font(15 * icon_scale))
            color = theme.pill_text() if active else theme.text(a)
            p.setPen(color)
            self._draw_icon(p, key, glyphs.get(key) or glyph,
                            QtCore.QRectF(r.x(), r.y(), ICON_W, r.height()), icon_scale, color)
            # 文字：随宽度展开渐显，裁剪在本项矩形内
            extra = self.full_w[i] - ICON_W
            prog = clamp((r.width() - ICON_W) / extra, 0, 1) if extra > 0 else 0
            if prog > 0.02:
                p.save()
                p.setClipRect(r.adjusted(0, 0, -4, 0))
                p.setFont(self.font_)
                p.setPen(theme.pill_text(prog))
                p.drawText(QtCore.QRectF(r.x() + ICON_W - 4, r.y(), extra + 8, r.height()),
                           Qt.AlignmentFlag.AlignVCenter | Qt.AlignmentFlag.AlignLeft, label)
                p.restore()
            n = self.badges.get(key, 0)
            if n:
                p.setBrush(theme.sem("danger"))
                p.setPen(Qt.PenStyle.NoPen)
                p.drawEllipse(QtCore.QPointF(r.x() + ICON_W / 2 + 7, r.y() + 8), 3.2, 3.2)
        # 调整顺序模式：虚线框跟随平滑位置
        if self.edit_mode:
            p.setPen(QtGui.QPen(theme.text(0.5), 1.0, Qt.PenStyle.DashLine))
            p.setBrush(Qt.BrushStyle.NoBrush)
            for i, r in enumerate(rects):
                ar_i = _shift(i, r)
                p.drawRoundedRect(ar_i.adjusted(1, 1, -1, -1), ar_i.height() / 2, ar_i.height() / 2)
