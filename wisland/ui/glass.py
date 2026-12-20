# -*- coding: utf-8 -*-
"""毛玻璃背景。

后台线程用 GDI StretchBlt(HALFTONE) 把灵动岛身后的屏幕区域直接缩成很小的图（灵动岛自身已设为
不进入截图），再做一次平均模糊；主线程绘制时用平滑放大的纹理画刷填充形状 —— 边缘抗锯齿、任意形状。
截屏要等 DWM 回读（10~30ms），所以绝不能放在 UI 线程里。
"""
from __future__ import annotations

import ctypes
import threading
import time
from ctypes import wintypes as W

from PySide6 import QtCore, QtGui

WDA_EXCLUDEFROMCAPTURE = 0x11
DOWN = 5   # 缩小倍数（越大越糊）。12 时灵动岛只占缩略图 2~3 像素，身后的颜色全被平均掉，
           # 采出来是一片灰；5 能保留局部色彩，再加两次 3x3 平均仍然够柔。
BLUR_PASSES = 2            # 没有 numpy 时的退路：3x3 平均次数
BLUR_PASSES_LARGE = 3
BLUR_RADIUS = 3            # 缩略图上的模糊半径（× DOWN = 屏幕上的逻辑像素半径）
BLUR_ITER = 2              # 盒式模糊迭代次数：两次已达到 σ≈2.8 缩略图像素（≈14 逻辑像素）
LARGE_AREA = 42            # 缩略图短边超过这个像素就算“大面积”
VIBRANCE = 1.38            # 饱和度增益：模糊平均会把颜色拉灰，回补一下才有“玻璃透出桌面”的通透感

_u32 = ctypes.WinDLL("user32")
_gdi = ctypes.WinDLL("gdi32")
_u32.GetDC.restype = W.HDC
_u32.GetDC.argtypes = [W.HWND]
_u32.ReleaseDC.argtypes = [W.HWND, W.HDC]
_gdi.CreateCompatibleDC.restype = W.HDC
_gdi.CreateCompatibleDC.argtypes = [W.HDC]
_gdi.CreateDIBSection.restype = W.HBITMAP
_gdi.CreateDIBSection.argtypes = [W.HDC, ctypes.c_void_p, W.UINT, ctypes.POINTER(ctypes.c_void_p), W.HANDLE, W.DWORD]
_gdi.SelectObject.restype = W.HGDIOBJ
_gdi.SelectObject.argtypes = [W.HDC, W.HGDIOBJ]
_gdi.DeleteObject.argtypes = [W.HGDIOBJ]
_gdi.DeleteDC.argtypes = [W.HDC]
_gdi.SetStretchBltMode.argtypes = [W.HDC, ctypes.c_int]
_gdi.SetBrushOrgEx.argtypes = [W.HDC, ctypes.c_int, ctypes.c_int, ctypes.c_void_p]
_gdi.StretchBlt.argtypes = [W.HDC, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int,
                            W.HDC, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int, W.DWORD]
SRCCOPY = 0x00CC0020
CAPTUREBLT = 0x40000000
HALFTONE = 4


class BITMAPINFOHEADER(ctypes.Structure):
    _fields_ = [("biSize", W.DWORD), ("biWidth", W.LONG), ("biHeight", W.LONG), ("biPlanes", W.WORD),
                ("biBitCount", W.WORD), ("biCompression", W.DWORD), ("biSizeImage", W.DWORD),
                ("biXPelsPerMeter", W.LONG), ("biYPelsPerMeter", W.LONG), ("biClrUsed", W.DWORD),
                ("biClrImportant", W.DWORD)]


def exclude_from_capture(hwnd: int, on: bool = True) -> bool:
    try:
        return bool(_u32.SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE if on else 0))
    except Exception:  # noqa: BLE001
        return False


def _blur(img: QtGui.QImage, radius: int = 1, iterations: int = 1) -> QtGui.QImage:
    """盒式平均模糊：每次把 8 个邻域按 1/k 不透明度叠加（SourceOver），结果正好是平均值。

    没有 numpy 时的退路；radius>1 时先缩小再放大来近似大半径（缩小时用 SmoothTransformation）。
    """
    out = img
    for _ in range(iterations):
        if radius > 1:
            w, h = out.width(), out.height()
            small = out.scaled(max(2, w // (radius + 1)), max(2, h // (radius + 1)),
                               QtCore.Qt.AspectRatioMode.IgnoreAspectRatio,
                               QtCore.Qt.TransformationMode.SmoothTransformation)
            out = small.scaled(w, h, QtCore.Qt.AspectRatioMode.IgnoreAspectRatio,
                               QtCore.Qt.TransformationMode.SmoothTransformation)
        base = out.copy()
        p = QtGui.QPainter(out)
        k = 1
        for dx, dy in ((-1, 0), (1, 0), (0, -1), (0, 1), (-1, -1), (1, 1), (-1, 1), (1, -1)):
            k += 1
            p.setOpacity(1 / k)
            p.drawImage(dx, dy, base)
        p.end()
    return out


def _blur_np(img: QtGui.QImage, radius: int, iterations: int) -> QtGui.QImage | None:
    """可分离盒式模糊（numpy 累加和实现），三次迭代 ≈ 高斯模糊。

    radius 是“缩略图上的像素半径”，最终在屏幕上的模糊半径 = radius * DOWN。
    结构（条纹、图标边缘）会被彻底抹掉，但半径只有几十个逻辑像素，局部颜色仍然保留。
    """
    try:
        import numpy as np
    except Exception:  # noqa: BLE001
        return None
    try:
        w, h = img.width(), img.height()
        bpl = img.bytesPerLine()
        raw = np.frombuffer(img.constBits(), dtype=np.uint8, count=img.sizeInBytes())
        a = raw.reshape(h, bpl // 4, 4)[:, :w, :].astype(np.int32)      # BGRA
        r = max(1, int(radius))
        for _ in range(max(1, int(iterations))):
            for axis in (0, 1):
                if a.shape[axis] <= 2:
                    continue
                n = a.shape[axis]
                cum = np.cumsum(a, axis=axis)
                pad_shape = list(cum.shape)
                pad_shape[axis] = 1
                cum = np.concatenate([np.zeros(pad_shape, cum.dtype), cum], axis=axis)
                hi = np.minimum(np.arange(n) + r + 1, n)
                lo = np.maximum(np.arange(n) - r, 0)
                sums = np.take(cum, hi, axis=axis) - np.take(cum, lo, axis=axis)
                counts = (hi - lo).reshape([-1 if i == axis else 1 for i in range(a.ndim)])
                a = np.clip(sums / counts + 0.5, 0, 255).astype(np.int32)
        a[:, :, 3] = 255
        out = QtGui.QImage(np.ascontiguousarray(a, dtype=np.uint8).tobytes(), w, h,
                           4 * w, QtGui.QImage.Format.Format_RGB32).copy()
        return out
    except Exception:  # noqa: BLE001
        return None


def _vibrance(img: QtGui.QImage, k: float = VIBRANCE) -> QtGui.QImage:
    """把模糊后偏灰的颜色重新拉出饱和度（近似 Windows Acrylic 的 saturation boost）。

    c' = gray + (c - gray) * k，亮度不变、只放大色度，所以不会把深色桌面提亮成灰白。
    numpy 是本运行时自带的；万一环境里没有，就原样返回，只是少一层艳丽，不影响正确性。
    """
    if k <= 1.001:
        return img
    try:
        import numpy as np
    except Exception:  # noqa: BLE001
        return img
    try:
        w, h, bpl = img.width(), img.height(), img.bytesPerLine()
        raw = np.frombuffer(img.constBits(), dtype=np.uint8, count=img.sizeInBytes())
        arr = raw.reshape(h, bpl // 4, 4)[:, :w, :].astype(np.float32)   # BGRA
        rgb = arr[:, :, :3]
        gray = (arr[:, :, 2] * 0.2126 + arr[:, :, 1] * 0.7152 + arr[:, :, 0] * 0.0722)[:, :, None]
        rgb += (rgb - gray) * (k - 1.0)
        np.clip(rgb, 0.0, 255.0, out=rgb)
        arr[:, :, 3] = 255.0
        out = QtGui.QImage(np.ascontiguousarray(arr, dtype=np.uint8).tobytes(), w, h,
                           4 * w, QtGui.QImage.Format.Format_RGB32).copy()
        return out
    except Exception:  # noqa: BLE001
        return img


def grab_tiny(px: int, py: int, pw: int, ph: int, tw: int, th: int) -> QtGui.QImage | None:
    """物理像素区域 -> tw x th 的缩略图（HALFTONE 面积平均）。线程安全。"""
    sdc = _u32.GetDC(None)
    if not sdc:
        return None
    mdc = _gdi.CreateCompatibleDC(sdc)
    bmi = BITMAPINFOHEADER(ctypes.sizeof(BITMAPINFOHEADER), tw, -th, 1, 32, 0, 0, 0, 0, 0, 0)
    bits = ctypes.c_void_p()
    hbmp = _gdi.CreateDIBSection(mdc, ctypes.byref(bmi), 0, ctypes.byref(bits), None, 0)
    img = None
    try:
        if hbmp and bits.value:
            old = _gdi.SelectObject(mdc, hbmp)
            _gdi.SetStretchBltMode(mdc, HALFTONE)
            _gdi.SetBrushOrgEx(mdc, 0, 0, None)
            if _gdi.StretchBlt(mdc, 0, 0, tw, th, sdc, px, py, pw, ph, SRCCOPY):   # 不用 CAPTUREBLT：它会让分层窗口闪烁
                buf = ctypes.string_at(bits.value, tw * th * 4)
                img = QtGui.QImage(buf, tw, th, tw * 4, QtGui.QImage.Format.Format_RGB32).copy()
            _gdi.SelectObject(mdc, old)
    finally:
        if hbmp:
            _gdi.DeleteObject(hbmp)
        _gdi.DeleteDC(mdc)
        _u32.ReleaseDC(None, sdc)
    return img


class Backdrop(QtCore.QObject):
    """后台截取 + 模糊。主线程调用 request() 告知要覆盖的区域，结果通过 ready 信号回到主线程。"""
    ready = QtCore.Signal(bool)          # changed

    def __init__(self):
        super().__init__()
        # (模糊小图, 对应的全局逻辑区域, 亮度)；整体替换，主线程读到的总是一致的一组
        self.state: tuple = (None, QtCore.QRect(), 0.5)
        self._sig = None
        self._lock = threading.Lock()
        self._want: tuple | None = None     # (逻辑区域, 物理区域)
        self._once = False                  # 只采一帧后自动休眠（关闭动态刷新时）
        self._interval = 0.1
        self._wake = threading.Event()
        self._stop = False
        self._enabled = True
        self._boost_until = 0.0
        self._thread = threading.Thread(target=self._run, name="wisland-glass", daemon=True)
        # 参与屏幕捕获时：只在自己截取背景的那一瞬间把灵动岛排除，截完立即恢复
        self.hwnd = 0
        self.self_exclude = False
        self._started = False

    def start(self):
        if not self._started:
            self._started = True
            self._thread.start()

    @property
    def tiny(self):
        return self.state[0]

    @property
    def rect(self):
        return self.state[1]

    @property
    def luminance(self):
        return self.state[2]

    def stop(self):
        self._stop = True
        self._wake.set()

    def set_enabled(self, on: bool):
        """毛玻璃总开关：关闭时立刻停止采样并释放上一帧背景图。"""
        on = bool(on)
        with self._lock:
            if self._enabled == on:
                return
            self._enabled = on
            if not on:
                self._want = None
                self._once = False
                self._sig = None
                self.state = (None, QtCore.QRect(), 0.5)
        self._wake.set()

    def pause(self):
        """暂停后台取背景，并立即唤醒等待中的线程使其尽快进入休眠。"""
        with self._lock:
            self._want = None
            self._once = False
        self._wake.set()

    def request(self, screen: QtGui.QScreen, grect: QtCore.QRect, interval: float,
                urgent: bool = False, once: bool = False):
        """grect：需要覆盖的全局逻辑区域；interval：期望的刷新间隔（秒）。"""
        if not self._enabled:
            return
        sg = screen.geometry()
        r = grect.intersected(sg)
        if r.width() < 4 or r.height() < 4:
            return
        dpr = screen.devicePixelRatio()
        # Qt6 在 Windows 上保持屏幕原点不缩放：物理 = 原点 + (逻辑 - 原点) * dpr
        px = sg.x() + round((r.x() - sg.x()) * dpr)
        py = sg.y() + round((r.y() - sg.y()) * dpr)
        phys = (px, py, round(r.width() * dpr), round(r.height() * dpr))
        with self._lock:
            if not self._enabled:
                return
            new = (QtCore.QRect(r), phys)
            moved = self._want is None or self._want[0] != new[0]
            self._want = new
            self._once = bool(once)
            self._interval = interval
        if urgent or moved:
            self._wake.set()

    def _run(self):
        last = 0.0
        while not self._stop:
            with self._lock:
                interval = self._interval
                if time.perf_counter() < self._boost_until:
                    # 身后画面刚变化过：短时间提速，既跟手又不会长期高帧率空转
                    interval = max(1 / 30, interval * 0.4)
                pending = self._enabled and self._want is not None
            if not pending:
                # 尚无采样区域（或毛玻璃已关闭）时等待请求，避免空循环争抢 CPU/GIL。
                self._wake.wait()
                self._wake.clear()
                continue
            self._wake.wait(max(0.0, interval - (time.perf_counter() - last)))
            self._wake.clear()
            if self._stop:
                break
            # 两次截图之间至少隔 1/45s，避免被连续唤醒时占满 CPU
            gap = time.perf_counter() - last
            if gap < 1 / 45:
                time.sleep(1 / 45 - gap)
            with self._lock:
                want = self._want if self._enabled else None
                once = self._once
            if want is None:
                continue
            last = time.perf_counter()
            try:
                self._capture(*want)
            except Exception:  # noqa: BLE001
                import traceback
                traceback.print_exc()
            if once:
                with self._lock:
                    # 单次采样完成后自动休眠；采样期间若又来了新请求则保留新请求
                    if self._want == want:
                        self._want = None
                        self._once = False

    def _sig_changed(self, old: bytes | None, new: bytes) -> bool:
        """比较两张 8x4 缩略签名，容忍 ±1 的合成/取整噪声。

        原来用逐字节严格相等：屏幕静止时签名也会有 ±1 的抖动，每次都判成“变了”，
        触发交叉淡入 → 灵动岛重绘 → 又被自己截进背景 → 又判成变了，形成自激循环，
        整圈边框跟着抽。现在只有平均差或明显变化的像素（通道差 > 16）达到阈值才算真的变了。
        """
        if old is None or len(old) != len(new):
            return True
        diffs = [abs(a - b) for a, b in zip(old, new)]
        mean_abs = sum(diffs) / len(diffs)
        if mean_abs >= 2.0:
            return True
        big = sum(1 for k in range(0, len(diffs) - 3, 4) if max(diffs[k:k + 3]) > 16)
        return big >= 6

    def _capture(self, r: QtCore.QRect, phys):
        tw, th = max(2, r.width() // DOWN), max(2, r.height() // DOWN)
        toggle = self.self_exclude and self.hwnd
        if toggle:
            # WDA_EXCLUDEFROMCAPTURE 是 DWM 异步生效的：设完立刻截屏，DWM 可能还没把岛排除掉，
            # 截出来一半有岛一半没岛 —— 自拍进背景 → 判定“变了” → 重绘 → 再自拍，整岛自激抽动。
            # 设完等 DWM 刷新一帧再截（后台线程里 30ms 可忽略）。
            _u32.SetWindowDisplayAffinity(self.hwnd, WDA_EXCLUDEFROMCAPTURE)
            time.sleep(0.03)
        try:
            img = grab_tiny(phys[0], phys[1], phys[2], phys[3], tw, th)
        finally:
            if toggle:
                _u32.SetWindowDisplayAffinity(self.hwnd, 0)
        if img is None:
            return
        img = img.convertToFormat(QtGui.QImage.Format.Format_ARGB32_Premultiplied)
        radius = BLUR_RADIUS + (1 if min(tw, th) >= LARGE_AREA else 0)
        blurred = _blur_np(img, radius, BLUR_ITER)
        if blurred is not None:
            img = blurred
        else:
            # 没有 numpy：退回 3x3 多次平均（半径小一些，但观感仍可接受）
            passes = BLUR_PASSES_LARGE if min(tw, th) >= LARGE_AREA else BLUR_PASSES
            img = _blur(img, 1, passes)
        img = _vibrance(img, VIBRANCE)
        img = img.convertToFormat(QtGui.QImage.Format.Format_RGB32)
        mode = QtCore.Qt.TransformationMode.SmoothTransformation
        sig = bytes(img.scaled(8, 4, QtCore.Qt.AspectRatioMode.IgnoreAspectRatio, mode).constBits())
        c = img.scaled(1, 1, QtCore.Qt.AspectRatioMode.IgnoreAspectRatio, mode).pixelColor(0, 0)
        lum = 0.2126 * c.redF() + 0.7152 * c.greenF() + 0.0722 * c.blueF()
        changed = r != self.rect or self._sig_changed(self._sig, sig)
        with self._lock:
            # 采样期间若总开关已被关闭或正在停止，丢弃这次结果，避免旧背景回写
            if not self._enabled or self._stop:
                return
            self._sig = sig
            self.state = (img, QtCore.QRect(r), lum)
            if changed:
                self._boost_until = time.perf_counter() + 0.5
        self.ready.emit(changed)

    def covers(self, grect: QtCore.QRect) -> bool:
        tiny, rect, _ = self.state
        return tiny is not None and rect.contains(grect)

    @staticmethod
    def brush_for(state, window_origin: QtCore.QPoint) -> QtGui.QBrush | None:
        if not state or state[0] is None:
            return None
        tiny, rect = state[0], state[1]
        b = QtGui.QBrush(tiny)
        tr = QtGui.QTransform()
        tr.translate(rect.x() - window_origin.x(), rect.y() - window_origin.y())
        tr.scale(rect.width() / tiny.width(), rect.height() / tiny.height())
        b.setTransform(tr)
        return b

    def brush(self, window_origin: QtCore.QPoint) -> QtGui.QBrush | None:
        """返回把模糊小图铺到窗口坐标的画刷。window_origin = 窗口左上角的全局坐标。"""
        tiny, rect, _ = self.state
        if tiny is None:
            return None
        b = QtGui.QBrush(tiny)
        tr = QtGui.QTransform()
        tr.translate(rect.x() - window_origin.x(), rect.y() - window_origin.y())
        tr.scale(rect.width() / tiny.width(), rect.height() / tiny.height())
        b.setTransform(tr)
        return b
