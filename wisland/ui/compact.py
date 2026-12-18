# -*- coding: utf-8 -*-
"""收起状态的内容（直接画在灵动岛上，不用子控件）。

三种内容，优先级：临时活动 > 正在播放 > 常态（时间 + 天气 + 未读小圆点）。
"""
from __future__ import annotations

import math
import time

from PySide6 import QtCore, QtGui

from ..core.config import cfg
from .anim import clamp, ease_out
from .theme import KIND_COLORS, G, W, icon_font, theme, ui_font
from .widgets import rounded_pixmap

Qt = QtCore.Qt
H_IDLE = 34
H_MEDIA = 36
H_ACT = 40
H_SUB = 60          # 实时字幕：上日语、下中文两行
W_VERT = 42         # 左右停靠时收起态竖向胶囊宽度
W_TEXT = 640        # 显示歌词 / 实时字幕时的胶囊宽度（约为普通收起态的 3 倍）
SUB_HOLD_S = 7.0    # 最后一句字幕之后保留多久再回到原来的视图


def _bat_color(pct: int, alpha: float = 1.0) -> QtGui.QColor:
    if pct <= 20:
        c = theme.sem("danger")
    elif pct <= 50:
        c = theme.sem("warn")
    else:
        c = theme.sem("ok")
    c.setAlphaF(alpha)
    return c


def _dev_glyph(kind: str) -> str:
    return {
        "headset": G.HEADSET,
        "mouse": G.MOUSE,
        "keyboard": G.KEYBOARD,
        "gamepad": G.GAME,
    }.get(kind, G.BT)


def draw_battery_ring(p: QtGui.QPainter, rect: QtCore.QRectF, pct: int, glyph: str,
                      alpha: float = 1.0, charging: bool = False):
    """绘制紧凑圆形电量环（中心小图标，外圈进度弧）。"""
    pct = max(0, min(100, int(pct)))
    ring = rect.adjusted(1.5, 1.5, -1.5, -1.5)
    trk = QtGui.QColor(theme.track())
    trk.setAlphaF(trk.alphaF() * alpha)
    p.setPen(QtGui.QPen(trk, 2.0, Qt.PenStyle.SolidLine, Qt.PenCapStyle.RoundCap))
    p.setBrush(Qt.BrushStyle.NoBrush)
    p.drawEllipse(ring)
    if pct > 0:
        col = theme.sem("ok") if charging else _bat_color(pct, alpha)
        col.setAlphaF(alpha)
        p.setPen(QtGui.QPen(col, 2.0, Qt.PenStyle.SolidLine, Qt.PenCapStyle.RoundCap))
        p.drawArc(ring, 90 * 16, -round(360 * 16 * pct / 100))
    p.setFont(icon_font(max(8, round(rect.height() * 0.44))))
    p.setPen(theme.text(0.92 * alpha))
    p.drawText(rect, Qt.AlignmentFlag.AlignCenter, glyph)
    if charging:
        # 充电标志：环右上角一枚绿色小圆底 + 闪电，避免只靠绿色描边区分
        p.save()
        r = max(3.6, rect.height() * 0.19)
        c = QtCore.QPointF(rect.right() - r - 0.2, rect.top() + r + 0.2)
        bg = theme.sem("ok")
        bg.setAlphaF(alpha)
        p.setPen(Qt.PenStyle.NoPen)
        p.setBrush(bg)
        p.drawEllipse(c, r, r)
        p.setPen(QtGui.QColor(255, 255, 255, int(235 * alpha)))
        p.setFont(icon_font(max(6, round(rect.height() * 0.30))))
        p.drawText(QtCore.QRectF(c.x() - r, c.y() - r, r * 2, r * 2),
                   Qt.AlignmentFlag.AlignCenter, G.BOLT)
        p.restore()


def draw_tomato(p: QtGui.QPainter, cx: float, cy: float, r: float, alpha: float = 1.0):
    """绘制小番茄图标（用于收起态番茄钟）。"""
    body = theme.sem("danger")
    body.setAlphaF(alpha)
    p.setPen(Qt.PenStyle.NoPen)
    p.setBrush(body)
    p.drawEllipse(QtCore.QPointF(cx, cy + r * 0.1), r, r * 0.88)
    leaf = theme.sem("ok")
    leaf.setAlphaF(alpha)
    p.setBrush(leaf)
    path = QtGui.QPainterPath()
    path.moveTo(cx, cy - r * 0.72)
    path.quadTo(cx - r * 0.55, cy - r * 1.15, cx - r * 0.48, cy - r * 0.55)
    path.quadTo(cx, cy - r * 0.65, cx + r * 0.48, cy - r * 0.55)
    path.quadTo(cx + r * 0.55, cy - r * 1.15, cx, cy - r * 0.72)
    p.drawPath(path)


class PetFace:
    """原创小形象（极简「发光双眼」风格）。

    常态：默认（东张西望）· 好奇（看向哪边那只眼变高）· 困倦（一分钟没人理）· 眨眼 · 惊讶（新消息）。
    鼠标靠近时随机换一种表情（不与上次重复）：
      开心 · 眨眼 · 爱心 · 星星眼 · 害羞 · 嘟嘴 · 眯眼
    s 为缩放（灵动岛上 1.0，主页上更大）。"""

    MOODS = ["happy", "wink", "love", "star", "shy", "pout", "squint"]

    def __init__(self):
        from .anim import Spring
        self.ex = Spring(0, 140, 0.8, 0.01)        # 视线
        self.ey = Spring(0, 140, 0.8, 0.01)
        self.lh = Spring(0, 160, 0.75, 0.003)      # 左眼下眼睑（开心月牙）
        self.rh = Spring(0, 160, 0.75, 0.003)      # 右眼下眼睑
        self.tired = Spring(0, 60, 1.0, 0.003)     # 上眼睑（困倦）
        self.wide = Spring(0, 220, 0.45, 0.003)    # 放大（惊讶 / 星星眼）
        self.morph = Spring(0, 200, 0.7, 0.003)    # 特殊形状（爱心 / 眯眼 / 嘟嘴）出现的程度
        self.blush = Spring(0, 120, 0.9, 0.003)
        self.mood = "default"
        self._last_mood = ""
        self._near = False
        self.blink_at = time.monotonic() + 2.5
        self.last_attention = time.monotonic()
        self.surprise_until = 0.0
        self._t = time.monotonic()
        self.spread = 0.0          # 被按压时两眼额外分开的距离（s=1 时的像素）
        self.tilt = 0.0            # 被按压时每只眼向外倾斜的角度
        self.jump = Spring(0.0, 360, 0.34, 0.35)      # 被戳时向上弹一下
        self.squish = Spring(0.0, 380, 0.5, 0.004)     # 按住时压扁
        self._poke_until = 0.0
        self._poke_mood: str | None = None
        self._last_poke = 0.0
        self._combo = 0
        self._fx: list[dict] = []                      # 戳击冒出的爱心 / 小星星

    # ---------- 事件 ----------
    def react(self, kind: str = "surprise"):
        self.last_attention = time.monotonic()
        if kind == "surprise":
            self.surprise_until = time.monotonic() + 1.4
            self.wide.v += 9.0

    def set_pressed(self, on: bool):
        self.squish.to(1.0 if on else 0.0, 420 if on else 300, 0.52 if on else 0.38)

    def poke(self, sx: float = 0.0):
        """被戳一下：弹跳 + 随机表情 + 冒出小爱心/星星。连续快戳会叠加。"""
        import random
        now = time.monotonic()
        self.last_attention = now
        if now - self._last_poke < 0.9:
            self._combo = min(6, self._combo + 1)
        else:
            self._combo = 1
        self._last_poke = now
        choices = ["happy", "wink", "love", "star", "shy", "pout", "squint", "laugh", "surprise"]
        choices = [c for c in choices if c != self._last_mood] or choices
        mood = "laugh" if (self._combo >= 3 and random.random() < 0.55) else random.choice(choices)
        self._poke_mood = mood
        self._last_mood = mood
        self._poke_until = now + (1.1 + min(3, self._combo - 1) * 0.12)
        self.jump.v = -(210.0 + 28.0 * min(3, self._combo - 1))
        self.wide.v += 7.0
        if mood in ("love", "shy", "laugh"):
            self.blush.v += 3.0
        n = 3 + min(5, self._combo)
        for _ in range(n):
            ang = random.uniform(-2.65, -0.5)         # 朝上半圆散开
            spd = random.uniform(46.0, 104.0)
            self._fx.append({
                "kind": random.choice(("heart", "star", "sparkle", "sparkle")),
                "x": sx + random.uniform(-9.0, 9.0),
                "y": random.uniform(-5.0, 2.0),
                "vx": math.cos(ang) * spd,
                "vy": math.sin(ang) * spd,
                "age": 0.0,
                "life": random.uniform(0.55, 0.95),
                "size": random.uniform(4.2, 7.2),
                "side": random.choice((-1, 1)),
            })
        if len(self._fx) > 36:
            self._fx = self._fx[-36:]

    def _step_fx(self, dt: float):
        if not self._fx:
            return
        alive = []
        for f in self._fx:
            f["age"] += dt
            if f["age"] >= f["life"]:
                continue
            f["vy"] += 62.0 * dt                      # 轻微重力，飘起来再落下
            f["vx"] *= (1.0 - min(1.0, 1.4 * dt))
            f["x"] += f["vx"] * dt
            f["y"] += f["vy"] * dt
            alive.append(f)
        self._fx = alive

    def _paint_fx(self, p: QtGui.QPainter, cx: float, cy: float, s: float, a: float):
        if not self._fx:
            return
        for f in self._fx:
            k = clamp(f["age"] / f["life"], 0.0, 1.0)
            al = a * (1.0 - k * k) * min(1.0, f["age"] / 0.07)
            if al <= 0.01:
                continue
            px = cx + f["x"] * s
            py = cy + f["y"] * s
            sz = f["size"] * s * (0.72 + 0.35 * math.sin(min(1.0, k * 3.0) * math.pi * 0.5))
            kind = f["kind"]
            if kind == "heart":
                col = QtGui.QColor(255, 105, 150)
            elif kind == "star":
                col = QtGui.QColor(255, 206, 96)
            else:
                col = QtGui.QColor(theme.on_color()) if theme.dark else QtGui.QColor(255, 128, 168)
            col.setAlphaF(al)
            p.setPen(Qt.PenStyle.NoPen)
            p.setBrush(col)
            if kind == "heart":
                p.drawPath(self._heart(px, py, sz))
            elif kind == "star":
                p.drawPath(self._sparkle(px, py, sz))
            else:
                p.drawEllipse(QtCore.QPointF(px, py), max(1.0, sz * 0.24), max(1.0, sz * 0.24))

    def _pick(self):
        import random
        choices = [m for m in self.MOODS if m != self._last_mood]
        self.mood = random.choice(choices)
        self._last_mood = self.mood

    # ---------- 状态推进 ----------
    def _step(self, look: QtCore.QPointF, near: bool, s: float):
        now = time.monotonic()
        dt = min(0.05, max(0.001, now - self._t))
        self._t = now
        if near and not self._near:
            self._pick()                       # 鼠标刚靠近：随机换表情
        elif not near and self._near:
            self.mood = "default"
        self._near = near
        if near:
            self.last_attention = now
        m = self.mood if near else "default"
        if now < self.surprise_until:
            m = "surprise"
        if now < self._poke_until and self._poke_mood:
            m = self._poke_mood
        self._m = m
        # 视线
        # 视线始终跟随光标：按“方向 + 距离”算位移，近处轻微、越远越明显
        dx, dy = look.x(), look.y()
        dist = math.hypot(dx, dy)
        if dist > 1e-6:
            amp = 0.12 + 0.88 * clamp(dist / (120.0 * s), 0.0, 1.0)
            tx = clamp(dx / dist, -1.0, 1.0) * amp
            ty = clamp(dy / dist, -1.0, 1.0) * amp
        else:
            tx = ty = 0.0
        if m == "shy":
            tx, ty = tx * 0.3 + 0.5, 0.75          # 害羞：看向斜下方
        self.ex.to(tx)
        self.ey.to(ty)
        self.lh.to({"happy": 1, "laugh": 1, "shy": 0.55, "wink": 1}.get(m, 0) if m != "wink" else 0)
        self.rh.to({"happy": 1, "laugh": 1, "shy": 0.55, "wink": 1}.get(m, 0))
        self.tired.to(0.55 if (now - self.last_attention > 60 and m == "default") else 0.0)
        self.wide.to({"star": 0.3, "surprise": 0.35}.get(m, 0.0))
        self.morph.to(1.0 if m in ("love", "squint", "pout") else 0.0)
        self.blush.to({"shy": 1.0, "love": 0.8, "happy": 0.5, "laugh": 0.6, "wink": 0.5}.get(m, 0.0))
        for sp in (self.ex, self.ey, self.lh, self.rh, self.tired, self.wide, self.morph, self.blush,
                   self.jump, self.squish):
            sp.step(dt)
        self._step_fx(dt)
        # 眨眼（特殊表情时不眨）
        dur = 0.16 + 0.18 * self.tired.x
        if now >= self.blink_at + dur:
            gap = 2.4 + (math.sin(now * 12.9898) * 0.5 + 0.5) * 3.2
            self.blink_at = now + gap * (1.6 if self.tired.x > 0.3 else 1.0)
        b = 0.0
        if self.blink_at <= now < self.blink_at + dur and m in ("default", "pout", "shy", "star"):
            b = math.sin((now - self.blink_at) / dur * math.pi)
        return b

    # ---------- 绘制 ----------
    @staticmethod
    def _heart(cx, cy, size) -> QtGui.QPainterPath:
        p = QtGui.QPainterPath()
        w = size
        p.moveTo(cx, cy + w * 0.42)
        p.cubicTo(cx - w * 0.9, cy - w * 0.05, cx - w * 0.45, cy - w * 0.75, cx, cy - w * 0.28)
        p.cubicTo(cx + w * 0.45, cy - w * 0.75, cx + w * 0.9, cy - w * 0.05, cx, cy + w * 0.42)
        p.closeSubpath()
        return p

    @staticmethod
    def _sparkle(cx, cy, r) -> QtGui.QPainterPath:
        p = QtGui.QPainterPath()
        p.moveTo(cx, cy - r)
        p.quadTo(cx, cy, cx + r, cy)
        p.quadTo(cx, cy, cx, cy + r)
        p.quadTo(cx, cy, cx - r, cy)
        p.quadTo(cx, cy, cx, cy - r)
        return p

    def paint(self, p: QtGui.QPainter, cx: float, cy: float, s: float, a: float,
              look: QtCore.QPointF, near: bool):
        b = self._step(look, near, s)
        m = getattr(self, "_m", "default")
        now = time.monotonic()
        tired = clamp(self.tired.x, 0, 1)
        wide = clamp(self.wide.x, -0.3, 1.0)
        morph = clamp(self.morph.x, 0, 1)
        lx, ly = self.ex.x, self.ey.x
        bounce = math.sin(now * 16) * 1.6 * s if m == "laugh" else 0.0
        base_w, base_h, gap = 11.0 * s, 15.0 * s, 15.0 * s
        eye_col = theme.text(0.95 * a)
        glow_col = QtGui.QColor(theme.on_color()) if theme.dark else QtGui.QColor(0, 0, 0, 0)
        pink = QtGui.QColor(255, 92, 138)
        # 被戳 / 被按住：整张脸弹跳并压扁，眼睛跟着外扩
        jump_y = self.jump.x * s
        sq = clamp(self.squish.x, -0.4, 1.3)
        did_xf = abs(jump_y) > 0.03 or abs(sq) > 0.003
        if did_xf:
            p.save()
            p.translate(cx, cy + jump_y)
            p.scale(1.0 + 0.11 * sq, 1.0 - 0.12 * sq)
            p.translate(-cx, -cy)
        centers = []
        for side in (-1, 1):
            p.save()
            try:
                # 被按压时两只眼睛各自向外倾斜（按在中间时最明显）
                _ex0 = cx + side * (gap / 2 + base_w / 2 + self.spread * s / 2) + self.ex.x * 5.0 * s
                _ey0 = cy + self.ey.x * 5.0 * s
                if abs(self.tilt) > 0.05:
                    p.translate(_ex0, _ey0)
                    p.rotate(side * self.tilt)
                    p.translate(-_ex0, -_ey0)
                hap = clamp(self.lh.x if side < 0 else self.rh.x, 0, 1)
                curious = 1.0 + 0.22 * max(0.0, lx * side)
                w = base_w * (1 + 0.12 * wide) * (1 + 0.25 * b)
                h = base_h * curious * (1 + 0.18 * wide) * (1 - 0.88 * b)
                ex = cx + side * (gap / 2 + base_w / 2 + self.spread * s / 2) + lx * 5.0 * s
                ey = cy + ly * 5.0 * s + bounce
                centers.append((ex, ey))
                r = QtCore.QRectF(ex - w / 2, ey - h / 2, w, max(1.6 * s, h))
                # 光晕
                if glow_col.alpha() and a > 0.05:
                    g = QtGui.QRadialGradient(r.center(), max(r.width(), r.height()) * 0.85)
                    c1 = QtGui.QColor(pink if m == "love" else glow_col)
                    c1.setAlpha(round(85 * a))
                    c2 = QtGui.QColor(c1)
                    c2.setAlpha(0)
                    g.setColorAt(0.0, c1)
                    g.setColorAt(1.0, c2)
                    p.setPen(Qt.PenStyle.NoPen)
                    p.setBrush(g)
                    p.drawEllipse(r.center(), r.width() * 0.95, r.height() * 0.75 + 3 * s)
                # 特殊形状：爱心 / 眯眼 ><
                if m == "love" and morph > 0.05:
                    pulse = 1.0 + 0.08 * math.sin(now * 7)
                    p.setPen(Qt.PenStyle.NoPen)
                    hc = QtGui.QColor(pink)
                    hc.setAlphaF(a * morph)
                    p.setBrush(hc)
                    p.drawPath(self._heart(ex, ey, 15 * s * pulse * (0.6 + 0.4 * morph)))
                    continue
                if m == "squint" and morph > 0.05:
                    pen = QtGui.QPen(eye_col, 2.6 * s, Qt.PenStyle.SolidLine, Qt.PenCapStyle.RoundCap, Qt.PenJoinStyle.RoundJoin)
                    p.setPen(pen)
                    p.setBrush(Qt.BrushStyle.NoBrush)
                    d = -side                               # 左眼 ">"、右眼 "<"
                    k = 5.5 * s * morph
                    path = QtGui.QPainterPath()
                    path.moveTo(ex - d * k, ey - k)
                    path.lineTo(ex + d * k, ey)
                    path.lineTo(ex - d * k, ey + k)
                    p.drawPath(path)
                    continue
                rad = min(w, r.height()) * 0.42
                eye = QtGui.QPainterPath()
                eye.addRoundedRect(r, rad, rad)
                if tired > 0.01:
                    lid = QtGui.QPainterPath()
                    lid.addRect(QtCore.QRectF(r.left() - 2, r.top() - 2, r.width() + 4, 2 + r.height() * 0.5 * tired))
                    eye = eye.subtracted(lid)
                if m == "pout" and morph > 0.05:
                    # 嘟嘴：内侧上眼角斜切出"小眉头"
                    lid = QtGui.QPainterPath()
                    lid.addRect(QtCore.QRectF(-r.width(), -r.height(), r.width() * 2.2, r.height() * 1.0))
                    tr = QtGui.QTransform()
                    tr.translate(r.center().x() - side * r.width() * 0.1, r.top() + r.height() * 0.32 * morph)
                    tr.rotate(side * -24 * morph)
                    eye = eye.subtracted(tr.map(lid))
                if hap > 0.01:
                    cut_r = r.width() * 0.9
                    cc = QtCore.QPointF(r.center().x(), r.bottom() + cut_r - r.height() * 0.62 * hap)
                    lid = QtGui.QPainterPath()
                    lid.addEllipse(cc, cut_r, cut_r)
                    eye = eye.subtracted(lid)
                if not eye.isEmpty():
                    p.setPen(Qt.PenStyle.NoPen)
                    p.setBrush(eye_col)
                    p.drawPath(eye)
                if m == "star" and r.height() > 6 * s:
                    sc = QtGui.QColor(20, 20, 26, round(220 * a)) if not theme.dark else QtGui.QColor(30, 30, 40, round(200 * a))
                    p.setBrush(sc)
                    p.drawPath(self._sparkle(ex + 1.4 * s, ey - 2.2 * s, 3.4 * s))
                    p.drawPath(self._sparkle(ex - 2.2 * s, ey + 3.0 * s, 1.6 * s))

            finally:
                p.restore()
        # 腮红
        bl = clamp(self.blush.x, 0, 1)
        if bl > 0.02:
            for (ex, ey), side in zip(centers, (-1, 1)):
                c = QtGui.QColor(255, 124, 162, round(150 * bl * a))
                p.setPen(Qt.PenStyle.NoPen)
                p.setBrush(c)
                p.drawEllipse(QtCore.QPointF(ex + side * 7.5 * s, ey + base_h * 0.55), 4.4 * s, 2.4 * s)
        # 嘴
        mx = cx + lx * 5.0 * s
        my = cy + base_h * 0.66 + ly * 3.0 * s + bounce
        mc = theme.text(0.9 * a)
        p.setBrush(Qt.BrushStyle.NoBrush)
        pen = QtGui.QPen(mc, 1.8 * s, Qt.PenStyle.SolidLine, Qt.PenCapStyle.RoundCap)
        if m in ("happy", "wink", "love", "shy"):
            path = QtGui.QPainterPath()
            mw = 7.0 * s
            path.moveTo(mx - mw / 2, my)
            path.quadTo(mx, my + 4.2 * s, mx + mw / 2, my)
            p.setPen(pen)
            p.drawPath(path)
        elif m == "laugh":
            path = QtGui.QPainterPath()
            mw = 9.0 * s
            path.moveTo(mx - mw / 2, my - 0.5 * s)
            path.quadTo(mx, my + 8.5 * s, mx + mw / 2, my - 0.5 * s)
            path.closeSubpath()
            p.setPen(Qt.PenStyle.NoPen)
            p.setBrush(mc)
            p.drawPath(path)
        elif m in ("star", "surprise"):
            p.setPen(pen)
            p.drawEllipse(QtCore.QPointF(mx, my + 1.5 * s), 2.4 * s, 2.8 * s)
        elif m == "pout":
            p.setPen(pen)
            p.drawLine(QtCore.QPointF(mx - 3 * s, my + 1.5 * s), QtCore.QPointF(mx + 3 * s, my + 1.5 * s))
        elif m == "squint":
            path = QtGui.QPainterPath()
            mw = 6.0 * s
            path.moveTo(mx - mw / 2, my)
            path.quadTo(mx, my + 3.5 * s, mx + mw / 2, my)
            p.setPen(pen)
            p.drawPath(path)
        if did_xf:
            p.restore()
        self._paint_fx(p, cx, cy, s, a)


class CompactView:
    def __init__(self):
        self.media: dict = {}
        self.cover: QtGui.QPixmap | None = None
        self.activity: dict | None = None
        self.badges: dict[str, int] = {}
        self.weather: tuple | None = None   # (glyph, "18°", font_family)
        self.ticker: list[tuple[str, float, float]] = []  # (name, price, pct)
        self._mode = "idle"
        self._mode_t = 0.0
        self._was_notice = False
        self._prev_view_before_notice = "clock"
        # 收起态视图（滚轮切换）：clock = 时间天气，pet = 可爱形象，music = 音乐
        self.views = ["clock", "pet", "music"]
        self.view = "clock"
        self._view_t = -10.0
        self._view_dir = 0                    # 滚轮切视图方向：内容轻微横移后归位
        self._last_frame_t = time.monotonic()
        self.look = QtCore.QPointF(0, 0)      # 光标相对胶囊中心的位置（形象的眼睛会看过去）
        self.near = False                      # 光标在附近（形象开心）
        self.pet = PetFace()
        self._bars = [0.0] * 4
        self._peak = 0.0
        # 歌词（由 app 设置：services.lyrics.Lyrics 或 None）
        self.lyrics = None
        self._lyr_w = 0.0
        # 吸附边（left/right 时收起态纵向收缩在屏幕两侧）
        self.edge = "top"
        # 无线设备 / 本机电池与番茄钟状态
        self.wireless: dict = {}
        self.pomodoro: dict = {}
        self.perf: dict = {}
        self._lyr_idx = -2
        self._lyr_prev = ""
        self._lyr_t = 0.0
        self._lyr_cur = ""
        # 实时字幕（收起态两行：日语 / 中文）
        self.sub_on = False
        self.sub_jp = ""
        self.sub_zh = ""
        self.sub_t = -100.0
        # 收起态音乐视图右侧的播放 / 暂停键（灵动岛坐标，绘制时更新）
        self.play_rect: QtCore.QRectF | None = None
        self.play_hover = 0.0
        # 摄像头隐私提醒：持续活动标识（独立于一次性通知）
        self.camera_on = False
        self.camera_app = ""
        self.camera_unknown = False
        self._camera_text_until = 0.0

    # --- 数据 ---
    def set_camera(self, on: bool, app: str = "", unknown: bool = False):
        was_on = self.camera_on
        self.camera_on = bool(on)
        self.camera_app = str(app or "")[:32]
        self.camera_unknown = bool(unknown)
        if self.camera_on and not was_on:
            # 开始使用时先在岛内短暂显示一行文字，之后收成纯图标常驻
            self._camera_text_until = time.monotonic() + 3.2
        elif not self.camera_on:
            self._camera_text_until = 0.0

    def set_media(self, m: dict):
        self.media = m or {}

    def set_lyrics(self, lyr):
        """设置当前歌曲的歌词；按最长一行确定胶囊宽度（避免每句都改变宽度）。"""
        self.lyrics = lyr if lyr else None
        self._lyr_idx, self._lyr_prev = -2, ""
        if self.lyrics:
            fm = QtGui.QFontMetrics(ui_font(13, W.Medium))
            widest = max(fm.horizontalAdvance(x) for x in self.lyrics.lines)
            self._lyr_w = clamp(widest + 160, W_TEXT, 760)      # 宽度按整首最长一句固定，不随每句变化
        else:
            self._lyr_w = 0.0

    def media_pos(self) -> float:
        m = self.media
        pos = float(m.get("position") or 0)
        if m.get("playing"):
            pos += time.monotonic() - float(m.get("stamp") or time.monotonic())
        dur = float(m.get("duration") or 0)
        return min(pos, dur) if dur > 0 else pos

    def lyric_now(self) -> tuple[int, str, str]:
        """-> (行号, 歌词, 翻译)；没有歌词 / 没在播放时行号为 -1。"""
        if not self.lyrics or not self.media.get("title"):
            return -1, "", ""
        return self.lyrics.at(self.media_pos())

    # --- 实时字幕 ---
    def set_sub_running(self, on: bool):
        self.sub_on = bool(on)
        if not on:
            self.sub_jp = self.sub_zh = ""
            self.sub_t = -100.0

    def set_sub(self, jp: str | None = None, zh: str | None = None):
        if jp is not None:
            self.sub_jp = jp
        if zh is not None:
            self.sub_zh = zh
        self.sub_t = time.monotonic()

    def sub_active(self) -> bool:
        return self.sub_on and bool(self.sub_jp or self.sub_zh) and time.monotonic() - self.sub_t < SUB_HOLD_S

    def set_cover(self, img):
        self.cover = rounded_pixmap(img, 26, 7) if img is not None else None

    def show_activity(self, act: dict, duration: float = 2.4):
        a = dict(act)
        now = time.monotonic()
        # 普通通知允许被设置临时关闭覆盖；音量/亮度等操作反馈不受影响
        if a.get("notice"):
            if not cfg.get("island.compact_notice_override", True):
                return
            self._prev_view_before_notice = self.view
        a["until"] = now + duration
        a["start"] = now
        self.activity = a
        self._was_notice = bool(a.get("notice"))

    def update_activity(self, **kw):
        """原地更新（例如连续调音量时不重新入场）。"""
        if self.activity:
            self.activity.update(kw)

    def set_view(self, v: str):
        if v in self.views and v != self.view:
            self.view = v
            self._view_t = time.monotonic()
            self._view_dir = 0

    def cycle_items(self) -> list[str]:
        raw = cfg.get("island.compact_cycle_items")
        if not isinstance(raw, list) or not raw:
            raw = self.views
        out = []
        for v in raw:
            if v in self.views and v not in out:
                out.append(v)
        return out or [self.view]

    def cycle_view(self, d: int):
        items = self.cycle_items()
        if self.view not in items:
            items = [self.view] + items
        i = items.index(self.view)
        self.view = items[(i + (1 if d < 0 else -1)) % len(items)]
        self._view_t = time.monotonic()
        self._view_dir = 1 if d < 0 else -1
        return self.view

    def auto_cycle_enabled(self) -> bool:
        if not bool(cfg.get("island.compact_auto_cycle", True)):
            return False
        try:
            return int(cfg.get("island.auto_cycle_s", 30) or 0) > 0
        except (TypeError, ValueError):
            return True

    def next_cycle_view(self) -> str:
        """按用户选择的「可轮播内容」前进到下一项；不在列表内时回到列表第一项。"""
        items = self.cycle_items()
        if not items:
            return self.view
        if self.view not in items:
            self.view = items[0]
        else:
            self.view = items[(items.index(self.view) + 1) % len(items)]
        self._view_t = time.monotonic()
        self._view_dir = -1
        return self.view

    def playing(self) -> bool:
        return bool(self.media.get("has_session") and self.media.get("playing") and self.media.get("title"))

    def focus_active(self) -> bool:
        p = self.pomodoro or {}
        return p.get("phase", "idle") != "idle" and bool(p.get("running") or p.get("remaining_s", 0) > 0)

    def mode(self) -> str:
        now = time.monotonic()
        prev_mode = self._mode
        # 临时通知到期后：按用户选择恢复之前内容，或回到默认展示内容
        if (self._was_notice and not (self.activity and now < self.activity.get("until", 0))
                and str(cfg.get("island.compact_restore", "previous")) == "default"):
            default = str(cfg.get("island.compact_default_view", "clock") or "clock")
            if default in self.views and self.view != default:
                self.view = default
            self._was_notice = False
        priority = cfg.get("island.compact_priority")
        if not isinstance(priority, list) or not priority:
            priority = ["notification", "camera", "subtitle", "media", "focus", "idle"]
        else:
            priority = list(priority)
            if "camera" not in priority:
                # 旧配置没有 camera 项：自动插到通知之后（或最前），保证升级后生效
                try:
                    priority.insert(priority.index("notification") + 1, "camera")
                except ValueError:
                    priority.insert(0, "camera")
        m = None
        for p in priority:
            if p == "notification":
                if self.activity and now < self.activity.get("until", 0):
                    m = "activity"
                    break
            elif p == "camera":
                # 摄像头刚开启时，无论当前是表情还是时钟视图，都先在岛内短时显示一行文字
                if self.camera_on and now < self._camera_text_until:
                    m = "camera"
                    break
            elif p == "subtitle":
                if self.sub_active():
                    m = "subtitle"
                    break
            elif p == "media":
                if self.playing() or self.view == "music":
                    m = "media"
                    break
            elif p == "focus":
                if self.focus_active():
                    m = "focus"
                    break
            elif p == "idle":
                m = "pet" if self.view == "pet" else "idle"
                break
            elif p in ("pet", "clock"):
                if (p == "pet" and self.view == "pet") or (p == "clock" and self.view != "pet"):
                    m = "pet" if p == "pet" else "idle"
                    break
        if m is None:
            m = "pet" if self.view == "pet" else "idle"
        if not (self.activity and now < self.activity.get("until", 0)):
            self.activity = None
        if m != self._mode:
            if prev_mode == "activity":
                self._was_notice = False
            self._mode = m
            self._mode_t = now
        return m

    def busy(self) -> bool:
        """是否需要活跃帧率（仅音乐 / 字幕 / 提醒 / 播放中，不含自动轮换视图）。"""
        return self.mode() in ("media", "activity", "subtitle") or self.playing()

    def needs_frame(self) -> bool:
        """收起空闲时是否真的需要重绘；没有变化就由 island 跳过 paint。"""
        m = self.mode()
        if m in ("media", "activity", "subtitle", "focus") or self.playing():
            return True
        now = time.monotonic()
        if m == "camera":
            # 只播放入场淡入；之后静态显示，到点由 next_wake_delay 唤醒切回普通视图
            return (now - self._mode_t) < 0.32
        if m == "pet":
            pet = self.pet
            # 眨眼到点 / 眨眼进行中
            if now >= pet.blink_at:
                return True
            # 情绪、视线、眼睑等弹簧仍在运动
            for sp in (pet.ex, pet.ey, pet.lh, pet.rh, pet.tired, pet.wide, pet.morph, pet.blush):
                if not sp.rest:
                    return True
            # 戳击跳跃 / 按住压扁 / 爱心星星粒子
            if not pet.jump.rest or not pet.squish.rest or pet._fx:
                return True
            return False
        # 时钟等静态视图只在整秒到点刷新时间 / 电量；不要被未显示的小形象眨眼计时拖住
        if now - self._last_frame_t >= 0.98:
            return True
        return False

    def next_wake_delay(self) -> float:
        """收起静止时距离下一次真正需要重绘的时间（秒），供 island 单次定时唤醒。"""
        now = time.monotonic()
        if self.busy():
            return 0.0
        m = self.mode()
        if m == "camera":
            if (now - self._mode_t) < 0.32:
                return 0.016
            return max(0.02, self._camera_text_until - now)
        pet = self.pet
        if m == "pet" or self.view == "pet":
            if now >= pet.blink_at:
                return 0.0
            for sp in (pet.ex, pet.ey, pet.lh, pet.rh, pet.tired, pet.wide, pet.morph, pet.blush,
                       pet.jump, pet.squish):
                if not sp.rest:
                    return 0.016
            if pet._fx:
                return 0.016
            return max(0.05, min(8.0, pet.blink_at - now))
        # 时间 / 日期 / 天气 / 电量：对齐下一次整秒刷新
        return max(0.05, 1.0 - (now - self._last_frame_t))

    def is_vertical(self) -> bool:
        return self.edge in ("left", "right")

    def _idle_items(self) -> dict:
        show_time = bool(cfg.get("island.show_time", True))
        show_date = show_time and bool(cfg.get("island.show_date", True))
        show_weather = bool(cfg.get("island.show_weather", True)) and bool(self.weather)
        devs: list[dict] = []
        if cfg.get("island.show_wireless", True):
            devs = list(self.wireless.get("devices") or [])
            # 蓝牙耳机优先占位：键盘/鼠标数量多时不把耳机挤出收起态
            if cfg.get("island.wireless_headset_first", True):
                devs.sort(key=lambda d: 0 if str(d.get("kind") or "") == "headset" else 1)
            try:
                limit = int(cfg.get("island.wireless_count") or 3)
            except (TypeError, ValueError):
                limit = 3
            devs = devs[:max(1, min(3, limit))]
        pc = self.wireless.get("pc") or {}
        show_pc = bool(cfg.get("island.show_pc_battery", True)) and bool(pc.get("present"))
        pomo = self.pomodoro or {}
        show_pomo = bool(cfg.get("island.show_pomodoro", True)) and pomo.get("phase", "idle") != "idle"
        show_perf = bool(cfg.get("island.show_perf", False)) and bool(self.perf.get("cpu") is not None)
        return {
            "time": show_time,
            "date": show_date,
            "weather": show_weather,
            "devices": devs,
            "pc": pc if show_pc else None,
            "pomo": pomo if show_pomo else None,
            "perf": self.perf if show_perf else None,
            "camera": bool(self.camera_on),
        }

    def _camera_label(self) -> str:
        if not self.camera_on:
            return ""
        if time.monotonic() >= self._camera_text_until:
            return ""
        if self.camera_unknown:
            return "状态未知"
        return "摄像头已启用"

    def _camera_item_w(self) -> float:
        if not self.camera_on:
            return 0.0
        label = self._camera_label()
        if label:
            fm = QtGui.QFontMetrics(ui_font(11.5, W.Medium))
            tw = min(96.0, fm.horizontalAdvance(label))
            return tw + 14.0
        return 26.0 + 6.0

    def _paint_camera_mark(self, p: QtGui.QPainter, cx: float, cy: float, a: float, radius: float = 10.0):
        col = theme.sem("warn") if self.camera_unknown else theme.sem("danger")
        bg = QtGui.QColor(col)
        bg.setAlphaF(0.16 * a)
        p.setPen(Qt.PenStyle.NoPen)
        p.setBrush(bg)
        p.drawEllipse(QtCore.QPointF(cx, cy), radius, radius)
        c2 = QtGui.QColor(col)
        c2.setAlphaF(a)
        p.setPen(c2)
        p.setFont(icon_font(radius * 1.15))
        p.drawText(QtCore.QRectF(cx - radius, cy - radius, radius * 2, radius * 2),
                   Qt.AlignmentFlag.AlignCenter, G.CAMERA)

    # --- 尺寸 ---
    def size_hint(self) -> tuple[float, float]:
        m = self.mode()
        nb = sum(1 for v in self.badges.values() if v)
        if m == "activity":
            a = self.activity
            t = a.get("type")
            if t in ("volume", "brightness"):
                return 280, H_ACT
            fm = QtGui.QFontMetrics(ui_font(13, W.DemiBold))
            w = 70 + fm.horizontalAdvance(a.get("title", "")) + QtGui.QFontMetrics(ui_font(12)).horizontalAdvance(a.get("sub", ""))
            return clamp(w + 24, 220, 460), H_ACT
        if m == "camera":
            if self.is_vertical():
                return W_VERT, 44.0
            label = "状态未知" if self.camera_unknown else "摄像头已启用"
            fm = QtGui.QFontMetrics(ui_font(12.5, W.Medium))
            w = fm.horizontalAdvance(label) + 46.0
            return clamp(w + nb * 12, 118, 280), H_IDLE
        if m == "subtitle":
            return W_TEXT + nb * 12, H_SUB                        # 固定宽度：说话时不会一直伸缩
        if m == "focus":
            m = "idle"
        if self.is_vertical():
            if m == "media":
                h = (96 if self.media.get("title") else 70) + (14 if nb else 0)
                return W_VERT, h
            if m == "pet":
                return W_VERT, 78 + (14 if nb else 0)
            it = self._idle_items()
            h = 16.0
            if it["time"]:
                h += 36.0
            if it["date"]:
                h += 14.0
            if it["weather"]:
                h += 36.0
            h += len(it["devices"]) * 36.0
            if it["pc"]:
                h += 36.0
            if it["pomo"]:
                h += 36.0
            if it["perf"]:
                h += 36.0
            if it["camera"]:
                h += 36.0
            if nb:
                h += 14.0
            return W_VERT, max(56.0, h)
        if m == "media":
            if not self.playing() and not self.media.get("title"):
                return 190 + nb * 12, H_MEDIA
            return max(300, self._lyr_w) + 34 + nb * 12, H_MEDIA
        if m == "pet":
            return 150 + nb * 14, H_IDLE
        it = self._idle_items()
        w = 24.0
        if it["time"]:
            w += 56.0
        if it["date"]:
            w += 36.0
        if it["weather"]:
            w += 58.0
        w += len(it["devices"]) * 54.0
        if it["pc"]:
            w += 52.0
        if it["pomo"]:
            w += 62.0
        if it["perf"]:
            w += 92.0
        if it["camera"]:
            w += self._camera_item_w()
        w += nb * 14.0
        return max(92.0, w), H_IDLE

    # --- 绘制 ---
    def paint(self, p: QtGui.QPainter, r: QtCore.QRectF, alpha: float, peak: float):
        if alpha <= 0.01 or r.width() < 40:
            return
        self._last_frame_t = time.monotonic()
        m = self.mode()
        now = time.monotonic()
        fade = ease_out((now - self._mode_t) / 0.28)
        # 滚轮切视图：内容沿切换方向轻微滑入并淡入，配合外层胶囊宽高弹簧，
        # 形成一次完整的「压扁 → 回弹 → 内容落位」动画，而不是硬切。
        enter_u = clamp((now - self._view_t) / 0.32, 0.0, 1.0)
        enter = ease_out(enter_u)
        slide = self._view_dir * (1.0 - enter) * 10.0 if self._view_dir else 0.0
        rise = (1.0 - enter) * 2.5 if self._view_dir else 0.0
        if m == "focus":
            fade_m = "idle"
        else:
            fade_m = m
        a = alpha * fade
        self._peak = self._peak * 0.6 + peak * 0.4
        p.save()
        p.setClipRect(r.adjusted(2, 2, -2, -2) if (self.is_vertical() and m not in ("activity", "subtitle"))
                      else r.adjusted(6, 0, -6, 0), Qt.ClipOperation.IntersectClip)
        if slide or rise:
            p.translate(slide, rise)
        if m != "media":
            self.play_rect = None
        if m == "activity":
            self._paint_activity(p, r, a)
        elif m == "camera":
            self._paint_camera(p, r, a)
        elif m == "subtitle":
            self._paint_subtitle(p, r, a)
        elif m == "media":
            if self.is_vertical():
                self._paint_media_vertical(p, r, a)
            elif not self.media.get("title"):
                self._paint_no_media(p, r, a)
            else:
                self._paint_media(p, r, a)
        elif fade_m == "pet":
            self._paint_pet(p, r, a)
        else:
            if self.is_vertical():
                self._paint_idle_vertical(p, r, a)
            else:
                self._paint_idle(p, r, a)
        p.restore()
        if m != "activity":
            self._paint_dots(p, r, alpha)

    def _paint_dots(self, p, r, alpha):
        """（已关闭）切换视图时不显示页码小圆点。"""
        return
        k = time.monotonic() - self._view_t
        if k > 1.4:
            return
        a = alpha * (1.0 if k < 0.9 else max(0.0, 1 - (k - 0.9) / 0.5))
        n = len(self.views)
        cx = r.center().x()
        y = r.bottom() - 4.5 if r.height() > 30 else r.bottom() - 3
        for i, v in enumerate(self.views):
            on = v == self.view
            p.setPen(Qt.PenStyle.NoPen)
            p.setBrush(theme.text((0.9 if on else 0.3) * a))
            w = 9 if on else 3.4
            x = cx + (i - (n - 1) / 2) * 9
            p.drawRoundedRect(QtCore.QRectF(x - w / 2, y - 1.7, w, 3.4), 1.7, 1.7)

    def _paint_camera(self, p, r, a):
        """摄像头开启瞬间的一行短提示（只显示文字，随后自动收成状态行里的纯图标）。"""
        label = "状态未知" if self.camera_unknown else "摄像头已启用"
        if self.is_vertical():
            p.setFont(ui_font(9.5, W.Medium))
            fm = QtGui.QFontMetrics(p.font())
            p.setPen(theme.text(0.94 * a))
            if fm.horizontalAdvance(label) > r.width() - 8:
                lines = (label[:3], label[3:])
            else:
                lines = (label,)
            lh = 14.0
            y0 = r.center().y() - lh * len(lines) / 2.0
            for i, line in enumerate(lines):
                p.drawText(QtCore.QRectF(r.x(), y0 + i * lh, r.width(), lh),
                           Qt.AlignmentFlag.AlignCenter, line)
            return
        p.setFont(ui_font(12.5, W.Medium))
        fm = QtGui.QFontMetrics(p.font())
        p.setPen(theme.text(0.95 * a))
        w = max(10.0, r.width() - 36.0)
        p.drawText(QtCore.QRectF(r.x() + 18.0, r.y(), w, r.height()),
                   Qt.AlignmentFlag.AlignVCenter | Qt.AlignmentFlag.AlignHCenter,
                   fm.elidedText(label, Qt.TextElideMode.ElideRight, int(w)))

    def _paint_subtitle(self, p, r, a):
        """两行字幕：上面日语（小字，较淡），下面中文（大字）；太长时保留结尾（最新的话）。"""
        x = r.x() + 18
        w = r.width() - 36 - (self._badges_w() if any(self.badges.values()) else 0)
        if any(self.badges.values()):
            self._badges(p, r.right() - 14, r.y() + 16, a)
        cy = r.center().y()
        fj, fz = ui_font(12), ui_font(15, W.DemiBold)
        fmj, fmz = QtGui.QFontMetrics(fj), QtGui.QFontMetrics(fz)

        def tail(fm, text):
            text = " ".join((text or "").split())
            if fm.horizontalAdvance(text) <= w:
                return text
            return fm.elidedText(text, Qt.TextElideMode.ElideLeft, int(w))
        jp = tail(fmj, self.sub_jp)
        zh = tail(fmz, self.sub_zh) or "…"
        top = QtCore.QRectF(x, cy - 22, w, 18)
        bot = QtCore.QRectF(x, cy - 3, w, 24)
        p.setFont(fj)
        p.setPen(theme.text(0.62 * a))
        p.drawText(top, Qt.AlignmentFlag.AlignVCenter | Qt.AlignmentFlag.AlignHCenter, jp)
        p.setFont(fz)
        p.setPen(theme.text(a))
        p.drawText(bot, Qt.AlignmentFlag.AlignVCenter | Qt.AlignmentFlag.AlignHCenter, zh)

    def _badges_w(self) -> float:
        return 12 + 12 * sum(1 for v in self.badges.values() if v)

    def _paint_no_media(self, p, r, a):
        cy = r.center().y()
        p.setFont(icon_font(14))
        p.setPen(theme.text(0.75 * a))
        p.drawText(QtCore.QRectF(r.x() + 16, r.y(), 22, r.height()), Qt.AlignmentFlag.AlignCenter, G.MUSIC)
        p.setFont(ui_font(13, W.Medium))
        p.setPen(theme.text2(a))
        p.drawText(QtCore.QRectF(r.x() + 46, r.y(), r.width() - 60, r.height()),
                   Qt.AlignmentFlag.AlignVCenter | Qt.AlignmentFlag.AlignLeft, "未在播放")
        _ = cy

    def _paint_pet(self, p, r, a):
        cx, cy = r.center().x(), r.center().y()
        vert = self.is_vertical()
        if vert and any(self.badges.values()):
            cy -= 7
        sx, sy = getattr(self, "squash", (1.0, 1.0))
        amount, rel = getattr(self, "press", (0.0, 0.0))
        amount = clamp(amount, 0.0, 1.2)
        side_w = abs(rel)                     # 0 = 按在中间，1 = 按在一端
        lean = -rel * min(1.0, amount * 1.6)   # 向没被按的一侧倾斜
        self.pet.spread = amount * (1 - side_w) * 9.0
        self.pet.tilt = amount * (1 - side_w) * 14.0
        p.save()
        p.translate(cx, cy)
        if vert:
            p.translate(0, lean * 14.0)
        else:
            p.translate(lean * 24.0, 0)            # 明显地偏向没被按的一侧
            p.rotate(lean * 18.0)
        p.scale(sx, sy)                       # 灵动岛被按压时表情一起被压扁
        p.translate(-cx, -cy)
        self.pet.paint(p, cx, cy - 1, 0.72 if vert else 1.0, a, self.look, self.near)
        p.restore()
        if vert:
            self._badges_vertical(p, r.center().x(), r.bottom() - 10, a)
        else:
            self._badges(p, r.right() - 14, cy, a)

    def _badges(self, p, right: float, cy: float, a: float) -> float:
        x = right
        for kind in ("mail", "wechat", "qq"):
            if self.badges.get(kind):
                c = QtGui.QColor(KIND_COLORS.get(kind, KIND_COLORS["other"]))
                c.setAlphaF(a)
                p.setPen(Qt.PenStyle.NoPen)
                p.setBrush(c)
                p.drawEllipse(QtCore.QPointF(x - 4, cy), 4, 4)
                x -= 13
        return x

    def _badges_vertical(self, p, cx: float, cy: float, a: float):
        active = [k for k in ("mail", "wechat", "qq") if self.badges.get(k)]
        if not active:
            return
        span = (len(active) - 1) * 9.0
        x0 = cx - span / 2.0
        for i, kind in enumerate(active):
            c = QtGui.QColor(KIND_COLORS.get(kind, KIND_COLORS["other"]))
            c.setAlphaF(a)
            p.setPen(Qt.PenStyle.NoPen)
            p.setBrush(c)
            p.drawEllipse(QtCore.QPointF(x0 + i * 9.0, cy), 3.2, 3.2)

    def _paint_idle(self, p, r, a):
        cy = r.center().y()
        it = self._idle_items()
        x = r.x() + 14
        if it["time"]:
            now = time.localtime()
            if it["date"]:
                p.setFont(ui_font(11, W.Medium, num=True))
                p.setPen(theme.text2(a))
                p.drawText(QtCore.QRectF(x, r.y(), 34, r.height()),
                           Qt.AlignmentFlag.AlignVCenter | Qt.AlignmentFlag.AlignLeft, time.strftime("%m/%d", now))
                x += 36
            p.setFont(ui_font(15, W.DemiBold, num=True))
            p.setPen(theme.text(a))
            txt = time.strftime("%H:%M", now)
            p.drawText(QtCore.QRectF(x, r.y(), 50, r.height()), Qt.AlignmentFlag.AlignVCenter | Qt.AlignmentFlag.AlignLeft, txt)
            x += 54
        if it["weather"]:
            glyph, temp = self.weather[0], self.weather[1]
            fam = self.weather[2] if len(self.weather) > 2 else None
            f = icon_font(13)
            if fam:
                f.setFamily(fam)
            p.setFont(f)
            p.setPen(theme.text2(a))
            p.drawText(QtCore.QRectF(x, r.y(), 18, r.height()), Qt.AlignmentFlag.AlignCenter, glyph)
            p.setFont(ui_font(13, W.Medium, num=True))
            fm = QtGui.QFontMetrics(p.font())
            tw = fm.horizontalAdvance(temp)
            p.drawText(QtCore.QRectF(x + 20, r.y(), tw + 2, r.height()), Qt.AlignmentFlag.AlignVCenter, temp)
            x += 26 + tw
        for dev in it["devices"]:
            pct = int(dev.get("pct", 0))
            draw_battery_ring(p, QtCore.QRectF(x, cy - 10, 20, 20), pct, _dev_glyph(dev.get("kind", "")), a,
                              bool(dev.get("charging")))
            p.setFont(ui_font(11.5, W.DemiBold, num=True))
            p.setPen(theme.text2(a))
            p.drawText(QtCore.QRectF(x + 22, r.y(), 30, r.height()), Qt.AlignmentFlag.AlignVCenter, f"{pct}%")
            x += 54
        if it["pc"]:
            pc = it["pc"]
            pct = int(pc.get("pct", 0))
            draw_battery_ring(p, QtCore.QRectF(x, cy - 10, 20, 20), pct, G.BATTERY, a, bool(pc.get("charging")))
            p.setFont(ui_font(11.5, W.DemiBold, num=True))
            p.setPen(theme.text2(a))
            p.drawText(QtCore.QRectF(x + 22, r.y(), 30, r.height()), Qt.AlignmentFlag.AlignVCenter, f"{pct}%")
            x += 52
        if it["pomo"]:
            pm = it["pomo"]
            draw_tomato(p, x + 8, cy, 7.0, a)
            sec = max(0, int(pm.get("remaining_s", 0)))
            p.setFont(ui_font(12, W.DemiBold, num=True))
            p.setPen(theme.sem("danger") if pm.get("phase") == "focus" else theme.sem("ok"))
            p.drawText(QtCore.QRectF(x + 18, r.y(), 42, r.height()), Qt.AlignmentFlag.AlignVCenter,
                       f"{sec // 60:02d}:{sec % 60:02d}")
        if it["perf"]:
            pf = it["perf"]
            p.setFont(icon_font(12))
            p.setPen(theme.text2(a))
            p.drawText(QtCore.QRectF(x, r.y(), 16, r.height()), Qt.AlignmentFlag.AlignVCenter, G.CPU)
            p.setFont(ui_font(11.5, W.DemiBold, num=True))
            p.setPen(theme.text(a))
            p.drawText(QtCore.QRectF(x + 16, r.y(), 34, r.height()), Qt.AlignmentFlag.AlignVCenter,
                       f"{round(pf.get('cpu') or 0)}%")
            p.setFont(icon_font(12))
            p.setPen(theme.text2(a))
            p.drawText(QtCore.QRectF(x + 50, r.y(), 16, r.height()), Qt.AlignmentFlag.AlignVCenter, G.WINDOWS)
            p.setFont(ui_font(11.5, W.DemiBold, num=True))
            p.setPen(theme.text(a))
            p.drawText(QtCore.QRectF(x + 66, r.y(), 34, r.height()), Qt.AlignmentFlag.AlignVCenter,
                       f"{round(pf.get('mem_pct') or 0)}%")
            x += 92.0
        if it["camera"]:
            label = self._camera_label()
            if label:
                p.setFont(ui_font(11.5, W.Medium))
                fm = QtGui.QFontMetrics(p.font())
                cw = min(96, fm.horizontalAdvance(label))
                if cw > 3:
                    p.setPen(theme.text(0.94 * a))
                    p.drawText(QtCore.QRectF(x, r.y(), cw + 2, r.height()),
                               Qt.AlignmentFlag.AlignVCenter | Qt.AlignmentFlag.AlignLeft,
                               fm.elidedText(label, Qt.TextElideMode.ElideRight, int(cw)))
            else:
                self._paint_camera_mark(p, x + 10.0, cy, a, 10.0)
                x += 24.0
        self._badges(p, r.right() - 14, cy, a)

    def _paint_idle_vertical(self, p, r, a):
        """左右停靠的竖向收起胶囊（参考图一：时间上下两行 -> 天气 -> 无线设备电量圆环 -> 电脑电量 -> 番茄钟）。"""
        it = self._idle_items()
        cx = r.center().x()
        y = r.y() + 8.0
        w = r.width()
        if it["time"]:
            now = time.localtime()
            p.setFont(ui_font(13.5, W.Bold, num=True))
            p.setPen(theme.text(a))
            p.drawText(QtCore.QRectF(r.x(), y, w, 16), Qt.AlignmentFlag.AlignCenter, time.strftime("%H", now))
            p.drawText(QtCore.QRectF(r.x(), y + 15, w, 16), Qt.AlignmentFlag.AlignCenter, time.strftime("%M", now))
            y += 36.0
            if it["date"]:
                p.setFont(ui_font(9.5, W.Medium, num=True))
                p.setPen(theme.text2(a))
                p.drawText(QtCore.QRectF(r.x(), y, w, 12), Qt.AlignmentFlag.AlignCenter, time.strftime("%m/%d", now))
                y += 14.0
        if it["weather"]:
            glyph, temp = self.weather[0], self.weather[1]
            fam = self.weather[2] if len(self.weather) > 2 else None
            f = icon_font(14)
            if fam:
                f.setFamily(fam)
            p.setFont(f)
            p.setPen(theme.text(0.92 * a))
            p.drawText(QtCore.QRectF(r.x(), y, w, 18), Qt.AlignmentFlag.AlignCenter, glyph)
            p.setFont(ui_font(11, W.Medium, num=True))
            p.setPen(theme.text2(a))
            p.drawText(QtCore.QRectF(r.x(), y + 18, w, 14), Qt.AlignmentFlag.AlignCenter, temp)
            y += 36.0
        for dev in it["devices"]:
            pct = int(dev.get("pct", 0))
            draw_battery_ring(p, QtCore.QRectF(cx - 10, y, 20, 20), pct, _dev_glyph(dev.get("kind", "")), a,
                              bool(dev.get("charging")))
            p.setFont(ui_font(10, W.DemiBold, num=True))
            p.setPen(theme.text2(a))
            p.drawText(QtCore.QRectF(r.x(), y + 21, w, 13), Qt.AlignmentFlag.AlignCenter, f"{pct}%")
            y += 36.0
        if it["pc"]:
            pc = it["pc"]
            pct = int(pc.get("pct", 0))
            draw_battery_ring(p, QtCore.QRectF(cx - 10, y, 20, 20), pct, G.BATTERY, a, bool(pc.get("charging")))
            p.setFont(ui_font(10, W.DemiBold, num=True))
            p.setPen(theme.text2(a))
            p.drawText(QtCore.QRectF(r.x(), y + 21, w, 13), Qt.AlignmentFlag.AlignCenter, f"{pct}%")
            y += 36.0
        if it["pomo"]:
            pm = it["pomo"]
            draw_tomato(p, cx, y + 8, 6.5, a)
            sec = max(0, int(pm.get("remaining_s", 0)))
            p.setFont(ui_font(10, W.DemiBold, num=True))
            p.setPen(theme.sem("danger") if pm.get("phase") == "focus" else theme.sem("ok"))
            p.drawText(QtCore.QRectF(r.x(), y + 19, w, 13), Qt.AlignmentFlag.AlignCenter,
                       f"{sec // 60:02d}:{sec % 60:02d}")
            y += 36.0
        if it["perf"]:
            pf = it["perf"]
            p.setFont(ui_font(10.5, W.DemiBold, num=True))
            p.setPen(theme.text(a))
            p.drawText(QtCore.QRectF(r.x(), y, w, 15), Qt.AlignmentFlag.AlignCenter,
                       f"CPU {round(pf.get('cpu') or 0)}%")
            p.setPen(theme.text2(a))
            p.drawText(QtCore.QRectF(r.x(), y + 16, w, 14), Qt.AlignmentFlag.AlignCenter,
                       f"内存 {round(pf.get('mem_pct') or 0)}%")
            y += 36.0
        if it["camera"]:
            label = self._camera_label()
            if label:
                p.setFont(ui_font(9.5, W.Medium))
                p.setPen(theme.text(0.94 * a))
                fm = QtGui.QFontMetrics(p.font())
                p.drawText(QtCore.QRectF(r.x() + 2, y + 4.0, w - 4, 28),
                           Qt.AlignmentFlag.AlignCenter,
                           fm.elidedText(label, Qt.TextElideMode.ElideRight, int(max(8, w - 6))))
            else:
                self._paint_camera_mark(p, cx, y + 10.0, a, 10.0)
            y += 36.0
        if any(self.badges.values()):
            self._badges_vertical(p, cx, r.bottom() - 10, a)

    def _paint_media_vertical(self, p, r, a):
        cx = r.center().x()
        y = r.y() + 8.0
        cr = QtCore.QRectF(cx - 13, y, 26, 26)
        p.setOpacity(a)
        if self.cover is not None:
            p.drawPixmap(cr.toRect(), self.cover)
        else:
            p.setPen(Qt.PenStyle.NoPen)
            p.setBrush(theme.card(1.4))
            p.drawRoundedRect(cr, 7, 7)
            p.setFont(icon_font(13))
            p.setPen(theme.text(0.8))
            p.drawText(cr, Qt.AlignmentFlag.AlignCenter, G.MUSIC)
        p.setOpacity(1.0)
        y += 32.0
        if self.media.get("title"):
            t = time.monotonic()
            pk = clamp(self._peak * 1.6, 0, 1)
            bx = cx - 10
            for i in range(4):
                target = 0.2 + pk * (0.55 + 0.45 * math.sin(t * (7.3 + i * 2.1) + i * 1.7) ** 2)
                self._bars[i] += (target - self._bars[i]) * 0.35
                bh = 3 + 11 * self._bars[i]
                br = QtCore.QRectF(bx + i * 5.5, y + 7 - bh / 2, 3.0, bh)
                p.setPen(Qt.PenStyle.NoPen)
                p.setBrush(theme.text(0.85 * a))
                p.drawRoundedRect(br, 1.5, 1.5)
            y += 18.0
        pr = QtCore.QRectF(cx - 13, y, 26, 26)
        self.play_rect = pr
        if self.play_hover > 0.01:
            p.setPen(Qt.PenStyle.NoPen)
            p.setBrush(theme.hover())
            p.setOpacity(a * self.play_hover)
            p.drawEllipse(pr)
            p.setOpacity(1.0)
        p.setFont(icon_font(13))
        p.setPen(theme.text(a))
        p.drawText(pr, Qt.AlignmentFlag.AlignCenter, G.PAUSE if self.media.get("playing") else G.PLAY)
        if any(self.badges.values()):
            self._badges_vertical(p, cx, r.bottom() - 9, a)

    def _paint_media(self, p, r, a):
        cy = r.center().y()
        x = r.x() + 6
        cr = QtCore.QRectF(x + 2, cy - 13, 26, 26)
        p.setOpacity(a)
        if self.cover is not None:
            p.drawPixmap(cr.toRect(), self.cover)
        else:
            p.setPen(Qt.PenStyle.NoPen)
            p.setBrush(theme.card(1.4))
            p.drawRoundedRect(cr, 7, 7)
            p.setFont(icon_font(13))
            p.setPen(theme.text(0.8))
            p.drawText(cr, Qt.AlignmentFlag.AlignCenter, G.MUSIC)
        p.setOpacity(1.0)
        # 最右侧：播放 / 暂停键（收起时也能直接点）；左边是音频律动条（跟随系统输出峰值）
        right = self._badges(p, r.right() - 14, cy, a) - 4 if any(self.badges.values()) else r.right() - 8
        pr = QtCore.QRectF(right - 28, cy - 14, 28, 28)
        self.play_rect = pr
        hov = self.play_hover
        if hov > 0.01:
            p.setPen(Qt.PenStyle.NoPen)
            p.setBrush(theme.hover() if hasattr(theme, "hover") else theme.card(1.2))
            p.setOpacity(a * hov)
            p.drawEllipse(pr.adjusted(1, 1, -1, -1))
            p.setOpacity(1.0)
        p.setFont(icon_font(14))
        p.setPen(theme.text(a))
        p.drawText(pr, Qt.AlignmentFlag.AlignCenter, G.PAUSE if self.media.get("playing") else G.PLAY)
        bars_w = 26
        bx = pr.left() - 6 - bars_w
        t = time.monotonic()
        pk = clamp(self._peak * 1.6, 0, 1)
        for i in range(4):
            target = 0.18 + pk * (0.55 + 0.45 * math.sin(t * (7.3 + i * 2.1) + i * 1.7) ** 2)
            self._bars[i] += (target - self._bars[i]) * 0.35
            h = 4 + 14 * self._bars[i]
            br = QtCore.QRectF(bx + i * 7, cy - h / 2, 3.6, h)
            c = theme.text(0.85 * a)
            p.setPen(Qt.PenStyle.NoPen)
            p.setBrush(c)
            p.drawRoundedRect(br, 1.8, 1.8)
        # 中间：当前歌词（有歌词时）或 标题 · 歌手，过长时滚动
        tx = cr.right() + 10
        tw = bx - 10 - tx
        title = self.media.get("title", "")
        artist = self.media.get("artist", "")
        text = f"{title}  ·  {artist}" if artist else title
        idx, line, tr = self.lyric_now()
        if line:
            lmode = cfg.get("media.lyrics_mode", "orig") or "orig"
            if lmode == "trans" and tr:
                text = tr
            elif lmode == "both" and tr:
                text = f"{line}  ·  {tr}"
            else:
                text = line
        if idx != self._lyr_idx:                      # 换行：旧行上移淡出，新行从下方淡入
            self._lyr_prev = self._lyr_cur if self._lyr_idx != -2 else ""
            self._lyr_idx, self._lyr_t = idx, t
        self._lyr_cur = text
        k = ease_out((t - self._lyr_t) / 0.32)
        p.setFont(ui_font(13, W.Medium))
        fm = QtGui.QFontMetrics(p.font())
        full = fm.horizontalAdvance(text)
        p.save()
        p.setClipRect(QtCore.QRectF(tx, r.y(), tw, r.height()))
        if k < 1 and self._lyr_prev:
            p.setPen(theme.text(a * (1 - k)))
            p.drawText(QtCore.QRectF(tx, r.y() - 9 * k, tw, r.height()),
                       Qt.AlignmentFlag.AlignVCenter | (Qt.AlignmentFlag.AlignHCenter if line else Qt.AlignmentFlag.AlignLeft),
                       fm.elidedText(self._lyr_prev, Qt.TextElideMode.ElideRight, int(tw)))
        p.translate(0, 9 * (1 - k) if self._lyr_prev else 0)
        p.setPen(theme.text(a * (k if self._lyr_prev else 1.0)))
        t = t - self._lyr_t                           # 滚动从这一行出现时开始计时
        if full <= tw:
            # 歌词居中显示；歌名 · 歌手靠左
            h_al = Qt.AlignmentFlag.AlignHCenter if line else Qt.AlignmentFlag.AlignLeft
            p.drawText(QtCore.QRectF(tx, r.y(), tw, r.height()), Qt.AlignmentFlag.AlignVCenter | h_al, text)
        else:
            gap = 40
            period = (full + gap) / 34.0      # 34 px/s
            ph = (t % (period + 2.0))
            off = 0 if ph < 2.0 else (ph - 2.0) * 34.0
            for k in (0, 1):
                p.drawText(QtCore.QRectF(tx - off + k * (full + gap), r.y(), full + 4, r.height()),
                           Qt.AlignmentFlag.AlignVCenter | Qt.AlignmentFlag.AlignLeft, text)
            # 两端渐隐
            for left in (True, False):
                g = QtGui.QLinearGradient(tx if left else tx + tw - 14, 0, tx + 14 if left else tx + tw, 0)
                g.setColorAt(0 if left else 1, QtGui.QColor(0, 0, 0, 255))
                g.setColorAt(1 if left else 0, QtGui.QColor(0, 0, 0, 0))
            # （渐隐需要独立图层，代价较高，这里省略，靠裁剪即可）
        p.restore()

    def _paint_activity(self, p, r, a):
        act = self.activity or {}
        cy = r.center().y()
        t = act.get("type")
        enter = ease_out((time.monotonic() - act.get("start", 0)) / 0.35)
        color = act.get("color")
        # 左侧图标圆
        d = 26
        cr = QtCore.QRectF(r.x() + 9, cy - d / 2, d, d)
        if color is not None:
            c = QtGui.QColor(color)
            c.setAlphaF(a)
            p.setPen(Qt.PenStyle.NoPen)
            p.setBrush(c)
            p.drawEllipse(cr)
            p.setPen(QtGui.QColor(255, 255, 255, round(255 * a)))
        else:
            p.setPen(theme.text(a))
        img = act.get("icon")
        if isinstance(img, QtGui.QPixmap):
            p.setOpacity(a)
            p.drawPixmap(cr.toRect(), img)
            p.setOpacity(1)
        else:
            p.setFont(icon_font(13 if color is not None else 16))
            p.drawText(cr, Qt.AlignmentFlag.AlignCenter, act.get("glyph", G.BELL))
        x = cr.right() + 10
        if t in ("volume", "brightness"):
            v = clamp(act.get("value", 0.0), 0, 1)
            bw = r.right() - 52 - x
            track = QtCore.QRectF(x, cy - 3, bw, 6)
            p.setPen(Qt.PenStyle.NoPen)
            p.setBrush(theme.track())
            p.drawRoundedRect(track, 3, 3)
            p.setBrush(theme.text(a))
            p.drawRoundedRect(QtCore.QRectF(x, cy - 3, max(6, bw * v * enter), 6), 3, 3)
            p.setFont(ui_font(12.5, W.DemiBold, num=True))
            p.setPen(theme.text(a))
            p.drawText(QtCore.QRectF(r.right() - 48, r.y(), 34, r.height()),
                       Qt.AlignmentFlag.AlignVCenter | Qt.AlignmentFlag.AlignRight,
                       "静音" if act.get("muted") else f"{round(v * 100)}")
            return
        title = act.get("title", "")
        sub = act.get("sub", "")
        p.setFont(ui_font(13, W.DemiBold))
        fm = QtGui.QFontMetrics(p.font())
        tw = fm.horizontalAdvance(title)
        avail = r.right() - 14 - x
        tc = act.get("title_color")
        p.setPen(QtGui.QColor(tc) if tc else theme.text(a))
        p.drawText(QtCore.QRectF(x, r.y(), min(tw + 2, avail), r.height()), Qt.AlignmentFlag.AlignVCenter | Qt.AlignmentFlag.AlignLeft,
                   fm.elidedText(title, Qt.TextElideMode.ElideRight, int(avail)))
        if sub and tw + 10 < avail:
            p.setFont(ui_font(12))
            fm2 = QtGui.QFontMetrics(p.font())
            sc = act.get("sub_color")
            p.setPen(QtGui.QColor(sc) if sc else theme.text2(a))
            sw = avail - tw - 10
            p.drawText(QtCore.QRectF(x + tw + 10, r.y(), sw, r.height()), Qt.AlignmentFlag.AlignVCenter | Qt.AlignmentFlag.AlignLeft,
                       fm2.elidedText(sub, Qt.TextElideMode.ElideRight, int(sw)))
