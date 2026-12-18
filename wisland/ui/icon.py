# -*- coding: utf-8 -*-
"""应用图标（简洁版）：浅灰蓝 squircle 底 + 两个并排的白色胶囊（蓝紫柔光）。
在保持原版极简双胶囊识别度的前提下，优化底板层次、胶囊立体感与细小星光。
运行时生成多尺寸 QIcon，并写出 icon.ico 与 icon_preview.png。"""
from __future__ import annotations

from pathlib import Path

from PySide6 import QtCore, QtGui

Qt = QtCore.Qt

ROOT = Path(__file__).resolve().parents[2]

_BG_TL = QtGui.QColor("#b7c8e6")
_BG_MID = QtGui.QColor("#8a9fc4")
_BG_BR = QtGui.QColor("#677b9d")
_CAP_TOP = QtGui.QColor("#ffffff")
_CAP_BOT = QtGui.QColor("#e3ebfa")
_GLOW = QtGui.QColor(150, 170, 255)


def _star_path(cx: float, cy: float, r: float) -> QtGui.QPainterPath:
    path = QtGui.QPainterPath()
    k = r * 0.26
    path.moveTo(cx, cy - r)
    path.quadTo(cx + k, cy - k, cx + r, cy)
    path.quadTo(cx + k, cy + k, cx, cy + r)
    path.quadTo(cx - k, cy + k, cx - r, cy)
    path.quadTo(cx - k, cy - k, cx, cy - r)
    path.closeSubpath()
    return path


def _render(size: int) -> QtGui.QPixmap:
    pm = QtGui.QPixmap(size, size)
    pm.fill(QtGui.QColor(0, 0, 0, 0))
    p = QtGui.QPainter(pm)
    p.setRenderHint(QtGui.QPainter.RenderHint.Antialiasing)
    p.setRenderHint(QtGui.QPainter.RenderHint.SmoothPixmapTransform)
    s = float(size)

    # 背景：柔和蓝灰 squircle，略带斜向光感
    bg = QtCore.QRectF(0, 0, s, s)
    bg_grad = QtGui.QLinearGradient(0, 0, s, s)
    bg_grad.setColorAt(0.0, _BG_TL)
    bg_grad.setColorAt(0.55, _BG_MID)
    bg_grad.setColorAt(1.0, _BG_BR)
    p.setPen(Qt.PenStyle.NoPen)
    p.setBrush(bg_grad)
    r = s * 0.225
    p.drawRoundedRect(bg, r, r)

    # 左上柔光 + 底部微暗，增加一点立体层次但保持干净
    glow = QtGui.QRadialGradient(s * 0.26, s * 0.18, s * 0.62)
    glow.setColorAt(0.0, QtGui.QColor(255, 255, 255, 95))
    glow.setColorAt(1.0, QtGui.QColor(255, 255, 255, 0))
    p.setBrush(glow)
    p.drawRoundedRect(bg, r, r)
    shade = QtGui.QLinearGradient(0, s * 0.66, 0, s)
    shade.setColorAt(0.0, QtGui.QColor(35, 48, 85, 0))
    shade.setColorAt(1.0, QtGui.QColor(35, 48, 85, 48))
    p.setBrush(shade)
    p.drawRoundedRect(bg, r, r)
    rim = QtGui.QPen(QtGui.QColor(255, 255, 255, 60))
    rim.setWidthF(max(1.0, s * 0.012))
    p.setPen(rim)
    p.setBrush(Qt.BrushStyle.NoBrush)
    inset = max(0.8, s * 0.008)
    p.drawRoundedRect(bg.adjusted(inset, inset, -inset, -inset), r - inset, r - inset)
    p.setPen(Qt.PenStyle.NoPen)

    # 两枚并排白色胶囊：柔光 + 轻阴影 + 高光渐变
    cap_w = s * 0.16
    cap_h = s * 0.44
    cap_r = cap_w / 2
    cy = s / 2
    gap = s * 0.105
    for sign in (-1, 1):
        cx = s / 2 + sign * (cap_w / 2 + gap / 2)
        glow_r = cap_w * 2.15
        g = QtGui.QRadialGradient(cx, cy, glow_r)
        c1 = QtGui.QColor(_GLOW)
        c1.setAlpha(165)
        c2 = QtGui.QColor(_GLOW)
        c2.setAlpha(0)
        g.setColorAt(0.0, c1)
        g.setColorAt(1.0, c2)
        p.setBrush(g)
        p.drawEllipse(QtCore.QPointF(cx, cy), glow_r, glow_r)

        # 胶囊下方轻阴影，让白色胶囊从底板上轻轻浮起
        shadow = QtCore.QRectF(cx - cap_w / 2, cy - cap_h / 2 + s * 0.022, cap_w, cap_h)
        p.setBrush(QtGui.QColor(38, 52, 92, 26))
        p.drawRoundedRect(shadow.adjusted(-s * 0.005, 0, s * 0.005, s * 0.008), cap_r, cap_r)

        cap = QtCore.QRectF(cx - cap_w / 2, cy - cap_h / 2, cap_w, cap_h)
        cg = QtGui.QLinearGradient(cap.topLeft(), cap.bottomRight())
        cg.setColorAt(0.0, _CAP_TOP)
        cg.setColorAt(0.55, QtGui.QColor("#f8faff"))
        cg.setColorAt(1.0, _CAP_BOT)
        p.setBrush(cg)
        p.drawRoundedRect(cap, cap_r, cap_r)
        # 顶部小高光，增加润泽感
        p.setBrush(QtGui.QColor(255, 255, 255, 180))
        p.drawRoundedRect(QtCore.QRectF(cx - cap_w * 0.28, cap.top() + cap_h * 0.06,
                                        cap_w * 0.56, cap_h * 0.12), cap_w * 0.2, cap_w * 0.2)

    # 极小的星光点缀：灵动但不抢双胶囊主体
    p.setBrush(QtGui.QColor(255, 255, 255, 190))
    p.drawPath(_star_path(s * 0.79, s * 0.23, s * 0.052))
    p.setBrush(QtGui.QColor(255, 255, 255, 135))
    p.drawEllipse(QtCore.QPointF(s * 0.215, s * 0.25), s * 0.017, s * 0.017)
    p.setBrush(QtGui.QColor(255, 255, 255, 105))
    p.drawEllipse(QtCore.QPointF(s * 0.81, s * 0.8), s * 0.012, s * 0.012)

    p.end()
    return pm


_ICON: QtGui.QIcon | None = None


def app_icon() -> QtGui.QIcon:
    global _ICON
    if _ICON is not None:
        return _ICON
    icon = QtGui.QIcon()
    for px in (16, 24, 32, 48, 64, 128, 256):
        icon.addPixmap(_render(px))
    _ICON = icon
    _write_files()
    return _ICON


def _dib_bytes(size: int) -> bytes:
    """把某一尺寸渲染成 ICO 内部使用的 32 位 BMP（DIB）数据。"""
    img = _render(size).toImage().convertToFormat(QtGui.QImage.Format.Format_ARGB32)
    body = bytearray()
    for y in range(size - 1, -1, -1):          # DIB 自下而上
        for x in range(size):
            c = img.pixelColor(x, y)
            body += bytes((c.blue(), c.green(), c.red(), c.alpha()))
    mask_row = ((size + 31) // 32) * 4
    body += bytes(mask_row * size)             # AND 掩码全 0（交给 alpha 通道）
    hdr = QtCore.QByteArray()
    import struct
    hdr = struct.pack("<IiiHHIIiiII", 40, size, size * 2, 1, 32, 0,
                      size * size * 4, 0, 0, 0, 0)
    return hdr + bytes(body)


def _png_bytes(size: int) -> bytes:
    buf = QtCore.QBuffer()
    buf.open(QtCore.QIODevice.OpenModeFlag.WriteOnly)
    _render(size).toImage().save(buf, "PNG")
    return bytes(buf.data())


def ico_bytes() -> bytes:
    """生成多尺寸 ICO（16~128 用 DIB，256 用 PNG），避免只有单张 256 时被系统劣化缩放。"""
    import struct
    sizes = [16, 20, 24, 32, 40, 48, 64, 128, 256]
    blobs = [(_png_bytes(s) if s >= 256 else _dib_bytes(s)) for s in sizes]
    out = bytearray(struct.pack("<HHH", 0, 1, len(sizes)))
    offset = 6 + 16 * len(sizes)
    for s, data in zip(sizes, blobs):
        out += struct.pack("<BBBBHHII", s if s < 256 else 0, s if s < 256 else 0,
                           0, 0, 1, 32, len(data), offset)
        offset += len(data)
    for data in blobs:
        out += data
    return bytes(out)


def _write_files():
    try:
        (ROOT / "icon.ico").write_bytes(ico_bytes())
    except Exception:  # noqa: BLE001
        pass
    try:
        _render(256).save(str(ROOT / "icon_preview.png"), "PNG")
    except Exception:  # noqa: BLE001
        pass