# -*- coding: utf-8 -*-
"""主题：浅色 / 深色毛玻璃配色、字体、图标码位。auto 模式按身后画面亮度自动切换。"""
from __future__ import annotations

import sys
from PySide6 import QtCore, QtGui

UI_FAMILIES = ["HarmonyOS Sans SC", "HarmonyOS Sans", "MiSans", "Microsoft YaHei UI", "Segoe UI"]
NUM_FAMILIES = ["HarmonyOS Sans", "Segoe UI", "Microsoft YaHei UI"]
ICON_FAMILIES = ["Segoe Fluent Icons", "Segoe MDL2 Assets"]


def _pick_installed_font(candidates: list[str], fallback: str) -> str:
    """通过注册表选出一个已安装的单字体名，避免 QFont.setFamilies 触发 Qt 全量字体库枚举。"""
    if sys.platform != "win32":
        return fallback
    try:
        import winreg
        installed: list[str] = []
        for root in (winreg.HKEY_LOCAL_MACHINE, winreg.HKEY_CURRENT_USER):
            try:
                with winreg.OpenKey(root, r"SOFTWARE\Microsoft\Windows NT\CurrentVersion\Fonts") as k:
                    i = 0
                    while True:
                        try:
                            name, _, _ = winreg.EnumValue(k, i)
                            installed.append(name.lower())
                            i += 1
                        except OSError:
                            break
            except OSError:
                pass
        for cand in candidates:
            key = cand.lower()
            if any(key in n for n in installed):
                return cand
    except Exception:  # noqa: BLE001
        pass
    return fallback


UI_FONT = _pick_installed_font(UI_FAMILIES, "Microsoft YaHei UI")
NUM_FONT = _pick_installed_font(NUM_FAMILIES, "Segoe UI")
ICON_FONT = _pick_installed_font(ICON_FAMILIES, "Segoe MDL2 Assets")


class G:
    """Segoe Fluent Icons 码位。"""
    HOME = "\uE80F"
    MESSAGE = "\uE8BD"
    MAIL = "\uE715"
    STOCK = "\uEAFC"
    SUN = "\uE706"
    CLOUD = "\uE753"
    SLIDERS = "\uE9E9"
    WINDOWS = "\uE7C4"
    CPU = "\uE950"
    PULSE = "\uE9D9"
    CLIP = "\uE77F"
    COPY = "\uE8C8"
    TRANSLATE = "\uF2B7"
    VOLUME = "\uE767"
    VOLUME_LOW = "\uE995"
    MUTE = "\uE74F"
    WIFI = "\uE701"
    BT = "\uE702"
    GLOBE = "\uE774"
    SNIP = "\uE924"
    PLAY = "\uE768"
    PAUSE = "\uE769"
    PREV = "\uE892"
    NEXT = "\uE893"
    PIN = "\uE718"
    UNPIN = "\uE77A"
    CLOSE = "\uE711"
    REFRESH = "\uE72C"
    CAMERA = "\uE722"
    POWER = "\uE7E8"
    SPEED = "\uEC4A"
    BOLT = "\uE945"
    OPEN = "\uE8A7"
    APPS = "\uECA5"
    GEAR = "\uE713"
    IMAGE = "\uE91B"
    CHECK = "\uE73E"
    BELL = "\uEA8F"
    CHAT = "\uE8F2"
    MUSIC = "\uE8D6"
    MONITOR = "\uE7F4"
    TRASH = "\uE74D"
    UP = "\uE74A"
    DOWN = "\uE74B"
    ADD = "\uE710"
    POINTER = "\uE8B0"
    EYE = "\uE890"
    EYE_OFF = "\uED1A"
    SEARCH = "\uE721"
    LIVE = "\uE720"   # 麦克风
    FOLDER = "\uE8B7"
    TIMER = "\uE916"
    CLOCK = "\uE823"
    HEADSET = "\uE7F6"
    MOUSE = "\uE962"
    KEYBOARD = "\uE765"
    GAME = "\uE7FC"
    BATTERY = "\uE83F"
    DEVICES = "\uE770"
    PHONE = "\uE8EA"       # 手机（蓝牙设备列表图标）
    PALETTE = "\uE790"
    PIN_POS = "\uE707"
    INFO = "\uE946"
    CALENDAR = "\uE787"   # 日历
    TASKS = "\uE9D5"      # 待办 / 任务清单
    CHEVRON_RIGHT = "\uE76C"
    CHEVRON_LEFT = "\uE76B"
    BACK = "\uE72B"
    LOCK = "\uE72E"
    SIGNAL = "\uE704"     # 无线信号（列表里的网络 / 设备占位）


def ui_font(px: float, weight: QtGui.QFont.Weight = QtGui.QFont.Weight.Normal, num: bool = False) -> QtGui.QFont:
    f = QtGui.QFont()
    f.setFamily(NUM_FONT if num else UI_FONT)
    f.setPixelSize(max(1, round(px)))
    f.setWeight(weight)
    f.setHintingPreference(QtGui.QFont.HintingPreference.PreferNoHinting)
    return f


def icon_font(px: float) -> QtGui.QFont:
    f = QtGui.QFont()
    f.setFamily(ICON_FONT)
    f.setPixelSize(max(1, round(px)))
    return f


W = QtGui.QFont.Weight


# 每个主题一套色板。文字色 text + 次级 / 弱化透明度 t2 / t3，均按各自玻璃底色单独调过对比度。
PALETTES = {
    "dark": {
        "dark": True, "text": (255, 255, 255), "t2": 0.66, "t3": 0.45,
        "tint": (28, 28, 34, 92), "card": (255, 255, 255, 26), "hover": (255, 255, 255, 30),
        "pill": (255, 255, 255, 52), "track": (255, 255, 255, 34), "fill": (255, 255, 255, 235),
        "on": "#3b82f6", "up": "#ff5a52", "down": "#35c98e",
        "rim1": (255, 255, 255, 60), "rim2": (255, 255, 255, 14), "outline": (0, 0, 0, 70),
        "menu": ("rgba(36,36,40,240)", "white", "rgba(255,255,255,40)"),
    },
    # 浅色：降低白色浓度，让模糊后的背景透出来；文字保持深色，主流背景上仍有足够对比度
    "light": {
        "dark": False, "text": (16, 18, 24), "t2": 0.74, "t3": 0.56,
        "tint": (238, 240, 245, 140), "card": (255, 255, 255, 150), "hover": (0, 0, 0, 14),
        "pill": (255, 255, 255, 250), "track": (0, 0, 0, 30), "fill": (255, 255, 255, 255),
        "on": "#2f6fe0", "up": "#d42c25", "down": "#08875a",
        "rim1": (255, 255, 255, 200), "rim2": (255, 255, 255, 60), "outline": (0, 0, 0, 40),
        "menu": ("rgba(248,248,250,245)", "#14161c", "rgba(0,0,0,18)"),
    },
    # 胭脂撞色：墨黑玻璃 + 胭脂粉 FF7CA2 强调色，正文白色
    "rouge": {
        "dark": True, "text": (255, 255, 255), "t2": 0.70, "t3": 0.50,
        "tint": (0, 0, 0, 148), "card": (255, 255, 255, 24), "hover": (255, 255, 255, 34),
        "pill": (255, 124, 162, 235), "pill_fg": "#000000", "track": (255, 255, 255, 36), "fill": "#FF7CA2",
        "on": "#FF7CA2", "on_fg": "#000000", "up": "#FF7CA2", "down": "#5fe0b0",
        "rim1": (255, 124, 162, 170), "rim2": (255, 124, 162, 40), "outline": (0, 0, 0, 140),
        "menu": ("rgba(8,8,10,245)", "white", "rgba(255,124,162,90)"),
    },
    # 晴空渐变：晴空亮蓝 32ABFD → 柔白浅杏 F7EFE1，正文深海军蓝（两端对比度都足够）
    "sky": {
        "dark": False, "text": (12, 32, 56), "t2": 0.78, "t3": 0.60,
        "tint": (50, 171, 253, 150), "tint2": (247, 239, 225, 172),
        "card": (255, 255, 255, 105), "hover": (255, 255, 255, 120),
        "pill": (255, 255, 255, 190), "track": (12, 32, 56, 34), "fill": (255, 255, 255, 250),
        "on": "#1667c9", "up": "#d42c25", "down": "#06805a",
        "rim1": (255, 255, 255, 210), "rim2": (255, 255, 255, 70), "outline": (12, 32, 56, 60),
        "menu": ("rgba(247,239,225,248)", "#0c2038", "rgba(50,171,253,70)"),
    },
}

THEME_NAMES = [("auto", "跟随背景自动"), ("light", "浅色毛玻璃"), ("dark", "深色毛玻璃"),
               ("rouge", "胭脂撞色"), ("sky", "晴空渐变"), ("custom", "自定义")]


def auto_second(accent: str) -> str:
    """没填渐变第二色时，由主色派生出协调的第二色：色相偏转 + 提亮；接近黑白时给一个靛蓝。"""
    ac = QtGui.QColor(accent or "")
    if not ac.isValid():
        ac = QtGui.QColor("#3b82f6")
    h, s, v = ac.hueF(), ac.saturationF(), ac.valueF()
    if s < 0.12:
        h, s = 0.58, 0.52
    v = min(1.0, max(0.45, v * 1.1))
    return QtGui.QColor.fromHsvF((h + 0.09) % 1.0, min(1.0, s), v).name()


class Theme(QtCore.QObject):
    changed = QtCore.Signal()

    def __init__(self, mode: str = "auto"):
        super().__init__()
        self.mode = mode
        self._lum = 0.5
        self.pal_name = None
        self._sem_name = "dark"
        # 自定义皮肤参数（默认与深色毛玻璃一致，用户改完立即重新生成色板）
        self._custom_dark = True
        self._custom_accent = "#3b82f6"
        self._custom_accent2 = ""
        self._custom_grad = False
        self._custom_alpha = 120
        self._glass_alpha = 255
        self._apply(mode if mode in PALETTES else "dark")

    # --- 自动切换（带滞回，避免在中间亮度来回跳） ---
    def feed_luminance(self, lum: float):
        import time as _t
        self._lum = self._lum * 0.8 + lum * 0.2
        if self.mode != "auto":
            return
        elif self.dark and self._lum > 0.64:
            want = False
        elif not self.dark and self._lum < 0.42:
            want = True
        else:
            want = self.dark
        if want == self.dark:
            self._flip_since = None
            return
        now = _t.monotonic()
        if self.mode == "auto":
            # 身后画面要持续越过阈值 3 秒才切换，滚动的网页之类不会让玻璃来回闪
            if getattr(self, "_flip_since", None) is None:
                self._flip_since = now
                return
            if now - self._flip_since < 3.0:
                return
        self._flip_since = None
        self._apply("dark" if want else "light")

    def set_mode(self, mode: str):
        self.mode = mode
        if mode == "custom":
            self._apply("custom")
            return
        pal = mode if mode in PALETTES else ("dark" if self.dark else "light")
        self._apply(pal)

    def set_custom(self, base: str, accent: str, tint_alpha: int,
                   accent2: str = "", gradient: bool = False):
        """自定义皮肤：基调（浅 / 深）+ 主色（可选渐变第二色）+ 玻璃浓度，改完立即重生成色板。"""
        self._custom_dark = str(base).lower() != "light"
        self._custom_accent = accent or "#3b82f6"
        self._custom_accent2 = accent2 or ""
        self._custom_grad = bool(gradient)
        try:
            self._custom_alpha = max(0, min(255, int(tint_alpha)))
        except Exception:  # noqa: BLE001
            self._custom_alpha = 120
        if self.mode == "custom":
            self._apply("custom", force=True)

    def _custom_rgb2(self) -> tuple[int, int, int]:
        """渐变第二色：没填时由主色派生，保证两色协调。"""
        c2 = QtGui.QColor(self._custom_accent2 or "")
        if not c2.isValid():
            c2 = QtGui.QColor(auto_second(self._custom_accent))
        return (c2.red(), c2.green(), c2.blue())

    def _make_custom(self, base: str) -> dict:
        p = dict(PALETTES[base])
        p.pop("tint2", None)
        t = list(p["tint"])
        t[3] = self._custom_alpha
        p["tint"] = tuple(t)
        ac = QtGui.QColor(self._custom_accent)
        if not ac.isValid():
            ac = QtGui.QColor("#3b82f6")
        rgb = (ac.red(), ac.green(), ac.blue())
        rgb2 = self._custom_rgb2()
        p["on"] = ac.name()
        p["pill"] = (*rgb, 238 if self._custom_dark else 250)
        p["fill"] = ac.name()
        p["rim1"] = (*rgb, 165 if self._custom_dark else 210)
        p["rim2"] = (*rgb, 36)
        lum = (0.299 * rgb[0] + 0.587 * rgb[1] + 0.114 * rgb[2]) / 255.0
        fg = "#000000" if lum > 0.62 else "#ffffff"
        p["pill_fg"] = fg
        p["on_fg"] = fg
        if self._custom_grad:
            p["pill2"] = (*rgb2, 238 if self._custom_dark else 250)
            l2 = (0.299 * rgb2[0] + 0.587 * rgb2[1] + 0.114 * rgb2[2]) / 255.0
            p["on2"] = QtGui.QColor(*rgb2).name()
            p["pill_fg2"] = "#000000" if l2 > 0.62 else "#ffffff"
            # 玻璃本身也带一点渐变：底色调 → 主色淡染，越靠边越有色
            t2 = list(p["tint"])
            t2[0], t2[1], t2[2] = rgb2
            t2[3] = int(max(0, min(255, self._custom_alpha * 0.42)))
            p["tint2"] = tuple(t2)
        return p

    def _apply(self, pal: str, force: bool = False):
        if pal == "custom":
            base = "dark" if self._custom_dark else "light"
            self.pal = self._make_custom(base)
            self.dark = self._custom_dark
            self._sem_name = base
        else:
            self.pal = PALETTES[pal]
            self.dark = self.pal["dark"]
            self._sem_name = pal
        changed = force or pal != self.pal_name
        self.pal_name = pal
        if changed:
            self.changed.emit()

    # --- 颜色（按当前主题的色板） ---
    def _c(self, key: str, a: float = 1.0) -> QtGui.QColor:
        c = QtGui.QColor(*self.pal[key]) if isinstance(self.pal[key], tuple) else QtGui.QColor(self.pal[key])
        c.setAlphaF(max(0.0, min(1.0, c.alphaF() * a)))
        return c

    def text(self, a: float = 1.0) -> QtGui.QColor:
        return self._c("text", a)

    def text2(self, a: float = 1.0) -> QtGui.QColor:
        return self._c("text", self.pal["t2"] * a)

    def text3(self, a: float = 1.0) -> QtGui.QColor:
        return self._c("text", self.pal["t3"] * a)

    def tint(self) -> QtGui.QColor:
        return self._c("tint")

    def set_glass_alpha(self, alpha: int):
        """全局玻璃透明度（0..255），对所有皮肤生效：0 = 完全透明，255 = 该皮肤原本的玻璃质感。"""
        try:
            a = max(0, min(255, int(alpha)))
        except Exception:  # noqa: BLE001
            a = 255
        if a == getattr(self, "_glass_alpha", 255):
            return
        self._glass_alpha = a
        self.changed.emit()

    def glass_alpha(self) -> float:
        """玻璃整体不透明度（所有预设与自定义皮肤共用同一逻辑），0 = 完全透明。"""
        try:
            return max(0.0, min(1.0, int(getattr(self, "_glass_alpha", 255)) / 255.0))
        except Exception:  # noqa: BLE001
            return 1.0

    def glass_solid(self) -> QtGui.QColor:
        """不采样背景时的轻量半透明底色：仍能透出桌面，但不靠不透明灰块遮挡。"""
        c = self.tint()
        floor = 150 if self.dark else 190
        c.setAlpha(min(235, max(c.alpha(), floor)))
        return c

    def tint_brush(self, rect: QtCore.QRectF) -> QtGui.QBrush:
        """玻璃色调：渐变主题用纵向渐变，其余为纯色。"""
        g2 = self.pal.get("tint2")
        if not g2:
            return QtGui.QBrush(self.tint())
        g = QtGui.QLinearGradient(rect.left(), rect.top(), rect.right() * 0.25 + rect.left() * 0.75, rect.bottom())
        g.setColorAt(0, self._c("tint"))
        g.setColorAt(1, QtGui.QColor(*g2))
        return QtGui.QBrush(g)

    def card(self, a: float = 1.0) -> QtGui.QColor:
        return self._c("card", a)

    def hover(self) -> QtGui.QColor:
        return self._c("hover")

    def active_pill(self) -> QtGui.QColor:
        """导航当前项的圆角底。"""
        return self._c("pill")

    def accent_grad(self) -> tuple[QtGui.QColor, QtGui.QColor] | None:
        """自定义皮肤的渐变主色（起止两色）；未开渐变时返回 None。"""
        return self._grad_pair("on", "on2")

    def _grad_pair(self, k1: str, k2: str) -> tuple[QtGui.QColor, QtGui.QColor] | None:
        v1, v2 = self.pal.get(k1), self.pal.get(k2)
        if not v2:
            return None
        c1 = QtGui.QColor(*v1) if isinstance(v1, tuple) else QtGui.QColor(v1 or "")
        c2 = QtGui.QColor(*v2) if isinstance(v2, tuple) else QtGui.QColor(v2 or "")
        if not (c1.isValid() and c2.isValid()):
            return None
        return c1, c2

    def pill_brush(self, rect: QtCore.QRectF) -> QtGui.QBrush:
        """当前项底块画刷：开了渐变就从左到右过渡，否则纯色。"""
        pair = self._grad_pair("pill", "pill2")
        if pair is None:
            return QtGui.QBrush(self.active_pill())
        g = QtGui.QLinearGradient(rect.left(), rect.top(), rect.right(), rect.bottom())
        g.setColorAt(0.0, pair[0])
        g.setColorAt(1.0, pair[1])
        return QtGui.QBrush(g)

    def accent_brush(self, rect: QtCore.QRectF) -> QtGui.QBrush:
        """强调色画刷（图标底块、进度条等）：开了渐变就从左到右过渡。"""
        pair = self._grad_pair("on", "on2")
        if pair is None:
            return QtGui.QBrush(self.accent)
        g = QtGui.QLinearGradient(rect.left(), rect.top(), rect.right(), rect.bottom())
        g.setColorAt(0.0, pair[0])
        g.setColorAt(1.0, pair[1])
        return QtGui.QBrush(g)

    def pill_text(self, a: float = 1.0) -> QtGui.QColor:
        """当前项（亮色底块）上的文字颜色。"""
        fg = self.pal.get("pill_fg")
        if not fg:
            return self.text(a)
        c = QtGui.QColor(fg)
        c.setAlphaF(max(0.0, min(1.0, a)))
        return c

    def track(self) -> QtGui.QColor:
        return self._c("track")

    def fill(self) -> QtGui.QColor:
        """滑块填充。"""
        return self._c("fill")

    @property
    def accent(self) -> QtGui.QColor:
        return self._c("on")

    def on_color(self) -> QtGui.QColor:
        return self._c("on")

    def on_fg(self, a: float = 1.0) -> QtGui.QColor:
        c = QtGui.QColor(self.pal.get("on_fg", "#ffffff"))
        c.setAlphaF(a)
        return c

    def up(self) -> QtGui.QColor:       # A 股习惯：红涨
        return self._c("up")

    def down(self) -> QtGui.QColor:     # 绿跌
        return self._c("down")

    def rim_top(self) -> QtGui.QColor:
        return self._c("rim1")

    def rim_bottom(self) -> QtGui.QColor:
        return self._c("rim2")

    def outline(self) -> QtGui.QColor:
        return self._c("outline")

    def menu_qss(self) -> tuple[str, str, str]:
        return self.pal["menu"]

    def qss_color(self, c: QtGui.QColor) -> str:
        return f"rgba({c.red()},{c.green()},{c.blue()},{c.alpha()})"

    def sem(self, name: str, a: float = 1.0) -> QtGui.QColor:
        return sem(name, a)


KIND_COLORS = {
    "qq": QtGui.QColor("#12b7f5"),
    "wechat": QtGui.QColor("#07c160"),
    "mail": QtGui.QColor("#ff9f0a"),
    "stock": QtGui.QColor("#ff5a52"),
    "other": QtGui.QColor("#8e8e93"),
}


# 语义色：各主题单独调过对比度，页面里不要再写死十六进制
SEMANTIC = {
    "dark": {"ok": "#35c98e", "warn": "#f59e0b", "danger": "#ff5a52",
             "info": "#4f9cff", "purple": "#a78bfa"},
    "light": {"ok": "#0a8f63", "warn": "#c2620a", "danger": "#d42c25",
              "info": "#2f6fe0", "purple": "#7c4ddb"},
    "rouge": {"ok": "#5fe0b0", "warn": "#ffb454", "danger": "#ff6b81",
              "info": "#7cc4ff", "purple": "#c79bff"},
    "sky": {"ok": "#06805a", "warn": "#c2620a", "danger": "#d42c25",
            "info": "#1667c9", "purple": "#6d4bd8"},
}


# 设置中心色板：跟随时下主题，保证设置窗口与灵动岛 / Dock 观感一致
SETTINGS_PALETTES = {
    "dark": {
        "sidebar": "#17181c", "content": "#1e1f24", "card": "#26272d", "border": "#33353d",
        "text1": "#f2f3f5", "text2": "#a4a8b3", "text3": "#737885",
        "accent": "#3b82f6", "accent_hover": "#2f6fe0", "on_accent": "#ffffff",
        "ok": "#35c98e", "off": "#4a4d57", "toggle": "#35c98e",
        "seg_bg": "#2a2c33", "seg_border": "#3a3d46", "seg_on": "#3d404a",
        "hover": "#30323a", "input": "#1b1c21",
        "nav_on": "#2f3139", "nav_hover": "#26282f", "nav_text": "#c9ccd4",
        "scroll": "rgba(255,255,255,45)",
    },
    "light": {
        "sidebar": "#eff1f5", "content": "#f7f8fb", "card": "#ffffff", "border": "#e5e7eb",
        "text1": "#111827", "text2": "#6b7280", "text3": "#9ca3af",
        "accent": "#2563eb", "accent_hover": "#1d4ed8", "on_accent": "#ffffff",
        "ok": "#22c55e", "off": "#d1d5db", "toggle": "#22c55e",
        "seg_bg": "#e7ebf2", "seg_border": "#d7dce6", "seg_on": "#ffffff",
        "hover": "#e5e7eb", "input": "#f9fafb",
        "nav_on": "#e2e6ef", "nav_hover": "#e7eaf0", "nav_text": "#374151",
        "scroll": "rgba(0,0,0,45)",
    },
    "rouge": {
        "sidebar": "#0d0d10", "content": "#131317", "card": "#1c1c22", "border": "#2e2e37",
        "text1": "#f6f6f8", "text2": "#b9b3bd", "text3": "#7d7783",
        "accent": "#FF7CA2", "accent_hover": "#f0608c", "on_accent": "#141416",
        "ok": "#5fe0b0", "off": "#4a4650", "toggle": "#FF7CA2",
        "seg_bg": "#221f26", "seg_border": "#3a3340", "seg_on": "#3d3542",
        "hover": "#2c2731", "input": "#17161b",
        "nav_on": "#2b242d", "nav_hover": "#221e26", "nav_text": "#d8d2dc",
        "scroll": "rgba(255,124,162,60)",
    },
    "sky": {
        "sidebar": "#e9f3fb", "content": "#f4f7fb", "card": "#ffffff", "border": "#d6e3ef",
        "text1": "#0c2038", "text2": "#4a637d", "text3": "#8499ad",
        "accent": "#1667c9", "accent_hover": "#1257ad", "on_accent": "#ffffff",
        "ok": "#06805a", "off": "#c9d6e2", "toggle": "#1667c9",
        "seg_bg": "#dfeaf5", "seg_border": "#c8d9e8", "seg_on": "#ffffff",
        "hover": "#dbe8f4", "input": "#f7fafd",
        "nav_on": "#d5e6f5", "nav_hover": "#e1edf8", "nav_text": "#27425e",
        "scroll": "rgba(12,32,56,45)",
    },
}


def settings_palette(override: str | None = None) -> dict:
    """设置中心色板。

    override 为 "light" / "dark" 时强制用对应色板（设置界面独立外观）；
    其余情况（"follow" / None）跟随灵动岛当前皮肤。
    """
    if override in SETTINGS_PALETTES:
        d = dict(SETTINGS_PALETTES[override])
    elif (theme.pal_name or "") == "custom":
        d = dict(SETTINGS_PALETTES["dark" if theme.dark else "light"])
    else:
        d = dict(SETTINGS_PALETTES.get(theme.pal_name or "dark", SETTINGS_PALETTES["dark"]))
    if (theme.pal_name or "") == "custom":
        ac = theme.accent.name()
        d.update({"accent": ac, "accent_hover": ac, "toggle": ac})
    return d


def sem(name: str, a: float = 1.0) -> QtGui.QColor:
    """语义色（ok / warn / danger / info / purple），按当前主题取色。"""
    base = getattr(theme, "_sem_name", None) or "dark"
    c = QtGui.QColor(SEMANTIC.get(base, SEMANTIC["dark"]).get(name, "#8e8e93"))
    c.setAlphaF(max(0.0, min(1.0, a)))
    return c


def apply_mode(mode: str):
    """按配置应用皮肤；所有皮肤共用同一个「玻璃透明度」，自定义皮肤再生成专属色板。"""
    try:
        from ..core.config import cfg
        theme.set_glass_alpha(cfg.get("skin.glass_alpha", 255))
    except Exception:  # noqa: BLE001
        pass
    if mode == "custom":
        try:
            from ..core.config import cfg
            theme.set_custom(cfg.get("skin.custom.base", "dark"),
                             cfg.get("skin.custom.accent", "#3b82f6"),
                             cfg.get("skin.custom.tint_alpha", 120),
                             cfg.get("skin.custom.accent2", "") or "",
                             bool(cfg.get("skin.custom.gradient", False)))
        except Exception:  # noqa: BLE001
            pass
        theme.set_mode("custom")
    else:
        theme.set_mode(mode)


theme = Theme()

