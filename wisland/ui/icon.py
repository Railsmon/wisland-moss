# -*- coding: utf-8 -*-
"""应用图标：浅灰蓝底 + 两个并排的白色胶囊（边缘蓝紫光晕）。
运行时生成多尺寸 QIcon，并写出 icon.ico 与 icon_preview.png。"""
from __future__ import annotations

from pathlib import Path

from PySide6 import QtCore, QtGui

Qt = QtCore.Qt

ROOT = Path(__file__).resolve().parents[2]

_BG_TOP = QtGui.QColor("#9fabc0")
_BG_BOT = QtGui.QColor("#667287")
_CAP_TOP = QtGui.QColor("#ffffff")
_CAP_BOT = QtGui.QColor("#e7edf7")
_GLOW = QtGui.QColor(138, 160, 255)      # 蓝紫光晕


def _render(size: int) -> QtGui.QPixmap:
    pm = QtGui.QPixmap(size, size)
    pm.fill(QtGui.QColor(0, 0, 0, 0))
    p = QtGui.QPainter(pm)
    p.setRenderHint(QtGui.QPainter.RenderHint.Antialiasing)
    p.setRenderHint(QtGui.QPainter.RenderHint.SmoothPixmapTransform)
    s = float(size)

    # 背景：浅灰蓝圆角方块（iOS 风格 squircle）
    bg = QtCore.QRectF(0, 0, s, s)
    bg_grad = QtGui.QLinearGradient(0, 0, 0, s)
    bg_grad.setColorAt(0, _BG_TOP)
    bg_grad.setColorAt(1, _BG_BOT)
    p.setPen(Qt.PenStyle.NoPen)
    p.setBrush(bg_grad)
    p.drawRoundedRect(bg, s * 0.225, s * 0.225)

    # 两个并排的竖向白色胶囊 + 蓝紫光晕
    cap_w = s * 0.16
    cap_h = s * 0.44
    cap_r = cap_w / 2
    cy = s / 2
    gap = s * 0.11
    for sign in (-1, 1):
        cx = s / 2 + sign * (cap_w / 2 + gap / 2)
        # 光晕
        glow_r = cap_w * 2.05
        g = QtGui.QRadialGradient(cx, cy, glow_r)
        c1 = QtGui.QColor(_GLOW)
        c1.setAlpha(150)
        c2 = QtGui.QColor(_GLOW)
        c2.setAlpha(0)
        g.setColorAt(0.0, c1)
        g.setColorAt(1.0, c2)
        p.setPen(Qt.PenStyle.NoPen)
        p.setBrush(g)
        p.drawEllipse(QtCore.QPointF(cx, cy), glow_r, glow_r)
        # 胶囊
        cap = QtCore.QRectF(cx - cap_w / 2, cy - cap_h / 2, cap_w, cap_h)
        cg = QtGui.QLinearGradient(cap.topLeft(), cap.bottomRight())
        cg.setColorAt(0, _CAP_TOP)
        cg.setColorAt(1, _CAP_BOT)
        p.setBrush(cg)
        p.drawRoundedRect(cap, cap_r, cap_r)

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
