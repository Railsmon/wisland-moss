# -*- coding: utf-8 -*-
"""wisland 入口：创建服务、页面、灵动岛，把信号连成"活动"提示。"""
from __future__ import annotations

import os
import sys
import threading
import time
import traceback
import winreg
from types import SimpleNamespace

from PySide6 import QtCore, QtGui, QtWidgets

from .core import bg
from .core.config import CONFIG_PATH, DATA_DIR, ROOT, cfg, expand

RUN_KEY = r"Software\Microsoft\Windows\CurrentVersion\Run"
SINGLE_KEY = "wisland-moss-single-ipc"
_SINGLE_SERVER = None       # QLocalServer 必须保活，否则被 GC 后 IPC 就断了
_SINGLE_MUTEX = None        # Windows 命名互斥体：同一安装目录只允许一个实例


class Actions(QtCore.QObject):
    """跨页面的动作（热键 / 快捷按钮共用）。"""

    def __init__(self, ctx):
        super().__init__()
        self.ctx = ctx
        self._trans_req = -1
        self._trans_show_page = False

    def translate_clipboard(self, show_page: bool = False):
        text = QtGui.QGuiApplication.clipboard().text().strip()
        if not text:
            self.ctx.island.activity({"glyph": _G().TRANSLATE, "title": "剪贴板里没有文字"}, 2.0)
            return
        self.translate_text(text, show_page)

    def translate_text(self, text: str, show_page: bool = False):
        from .ui.theme import G
        text = text.strip()[:4000]
        if not text:
            return
        rid = self.ctx.translate.translate(text)
        self._trans_req = rid
        self._trans_show_page = show_page
        trans = self.ctx.pages["trans"]
        if hasattr(trans, "ensure"):
            trans = trans.ensure()
        trans.start(text, rid)
        isl = self.ctx.island
        if show_page:
            isl.expand("trans")
        elif not isl.expanded:
            isl.activity({"glyph": G.TRANSLATE, "title": "翻译中…", "sub": text[:30]}, 20)

    def on_translated(self, rid: int, out: str):
        from .ui.theme import G
        isl = self.ctx.island
        if rid != self._trans_req or isl.expanded:
            return
        first = " ".join(out.split())
        isl.activity({"glyph": G.TRANSLATE, "title": first[:60], "sub": ""}, min(12.0, 3.5 + len(first) * 0.12))

    def on_trans_failed(self, rid: int, err: str):
        from .ui.theme import G
        if rid == self._trans_req and not self.ctx.island.expanded:
            self.ctx.island.activity({"glyph": G.TRANSLATE, "title": "翻译失败", "sub": err}, 4)


def _G():
    from .ui.theme import G
    return G


def _registered_autostart() -> str:
    try:
        with winreg.OpenKey(winreg.HKEY_CURRENT_USER, RUN_KEY) as k:
            return winreg.QueryValueEx(k, "wisland")[0]
    except OSError:
        return ""


def autostart_enabled() -> bool:
    return _registered_autostart().casefold() == _autostart_cmd().casefold()


def _launcher_exe():
    """品牌启动器（runtime\\灵动moss.exe）：由 pythonw.exe 复制并替换图标/版本信息得到，
    这样开始菜单、任务管理器里显示的都是灵动moss 的图标和名字。"""
    exe = ROOT / "runtime" / "灵动moss.exe"
    return exe if exe.is_file() else None


def _autostart_cmd() -> str:
    exe = _launcher_exe()
    if exe is not None:
        return f'"{exe}" -B "{ROOT / "run.pyw"}"'
    pyw = ROOT / "runtime" / "pythonw.exe"
    if pyw.is_file():
        return f'"{pyw}" -B "{ROOT / "run.pyw"}"'
    wscript = os.path.join(os.environ.get("SystemRoot", r"C:\Windows"), "System32", "wscript.exe")
    return f'"{wscript}" "{ROOT / "wisland.vbs"}"'


def fix_autostart():
    """把旧的自启命令（.venv / pythonw.exe / wisland.vbs）迁移到品牌启动器。"""
    cur = _registered_autostart()
    if not cur or cur.casefold() == _autostart_cmd().casefold():
        return
    low = cur.casefold()
    if (str(ROOT / "run.pyw").casefold() in low or "pythonw.exe" in low
            or "wisland.vbs" in low or str(ROOT).casefold() in low):
        try:
            set_autostart(True)
        except OSError:
            pass


def set_autostart(on: bool):
    with winreg.OpenKey(winreg.HKEY_CURRENT_USER, RUN_KEY, 0, winreg.KEY_SET_VALUE) as k:
        if on:
            winreg.SetValueEx(k, "wisland", 0, winreg.REG_SZ, _autostart_cmd())
        elif autostart_enabled():
            try:
                winreg.DeleteValue(k, "wisland")
            except OSError:
                pass


def _lock_owner_alive() -> bool:
    """锁文件里的进程是否真的还活着。

    品牌启动器改名后（pythonw.exe → 灵动moss.exe），Qt 会因为「锁内记录的进程名」与
    实际进程名不一致而永远判定锁有效；这里自己按 PID + 进程名判断，崩溃/被结束后能自动清理。
    """
    try:
        raw = (DATA_DIR / "wisland.lock").read_text(encoding="utf-8", errors="ignore")
        pid = int(raw.splitlines()[0].strip())
    except (OSError, ValueError, IndexError):
        return False
    try:
        import psutil
        if not psutil.pid_exists(pid):
            return False
        name = (psutil.Process(pid).name() or "").lower()
        return "灵动moss" in name or "python" in name
    except Exception:  # noqa: BLE001
        return False


def _send_to_running(cmd: str = "settings") -> bool:
    """把请求转交给已在运行的实例（再点一次桌面图标 = 让它打开设置，而不是静默退出）。"""
    try:
        from PySide6.QtNetwork import QLocalSocket
        s = QLocalSocket()
        s.connectToServer(SINGLE_KEY)
        if not s.waitForConnected(500):
            return False
        s.write(cmd.encode("utf-8"))
        s.flush()
        s.waitForBytesWritten(500)
        s.waitForDisconnected(300)
        s.abort()
        return True
    except Exception:  # noqa: BLE001
        return False


def _acquire_instance_mutex() -> bool:
    """同一安装目录只允许一个进程；重复启动直接转交给已有实例，不再新开第二个岛。"""
    global _SINGLE_MUTEX
    if os.name != "nt":
        return True
    try:
        import ctypes
        import hashlib
        name = "Local\\WislandMoss_" + hashlib.sha1(str(ROOT).lower().encode("utf-8")).hexdigest()[:16]
        k = ctypes.WinDLL("kernel32", use_last_error=True)
        k.CreateMutexW.argtypes = [ctypes.c_void_p, ctypes.c_bool, ctypes.c_wchar_p]
        k.CreateMutexW.restype = ctypes.c_void_p
        k.CloseHandle.argtypes = [ctypes.c_void_p]
        h = k.CreateMutexW(None, False, name)
        if not h:
            return True
        if ctypes.get_last_error() == 183:      # ERROR_ALREADY_EXISTS
            k.CloseHandle(h)
            return False
        _SINGLE_MUTEX = h
        return True
    except Exception:                           # noqa: BLE001
        return True


def main():
    if not _acquire_instance_mutex():
        # 已有实例：优先让它打开设置；若旧实例无响应，继续启动一个新实例，避免开始菜单点了没反应
        for _ in range(4):
            if _send_to_running("settings"):
                print("灵动moss 已在运行，已通知它打开设置")
                return 0
            time.sleep(0.35)
        print("灵动moss 旧实例无响应，重新启动")
    QtCore.QCoreApplication.setAttribute(QtCore.Qt.ApplicationAttribute.AA_DontCreateNativeWidgetSiblings)
    app = QtWidgets.QApplication(sys.argv)
    app.setQuitOnLastWindowClosed(False)
    app.setApplicationName("灵动moss")
    from .ui.icon import app_icon
    app.setWindowIcon(app_icon())
    bg.init()

    fix_autostart()

    from .services.audio import AudioService, BrightnessService, SessionMixer
    from .services.bluetooth import BluetoothService
    from .services.clash import ClashService
    from .services.clipboard import ClipboardService
    from .services.mailcheck import MailCheckService
    from .services.media import MediaService
    from .services.notify import NotifyService
    from .services.stocks import StockService
    from .services.system import PerfService, RadioService, WindowService
    from .services.lyrics import LyricsService
    from .services.translate import TranslateService
    from .services.weather import WeatherService, weather_glyph
    from .services.wireless import WirelessService
    from .services.wifi import WifiService
    from .services.focus import FocusService
    from .services.todo import TodoService
    from .services.schedule import ScheduleService
    from .services.camera_monitor import CameraMonitorService, ui_app_name as _cam_app
    from .ui.island import Island
    from .ui.dock import DockBar
    from .ui.pages.base import LazyPage
    from .ui.theme import KIND_COLORS, THEME_NAMES, G, apply_mode, theme

    apply_mode(cfg.get("island.theme", "auto"))
    ctx = SimpleNamespace()
    ctx.media = MediaService()
    ctx.audio = AudioService()
    ctx.mixer = SessionMixer()
    ctx.brightness = BrightnessService()
    ctx.radio = RadioService()
    ctx.windows = WindowService()
    ctx.notify = NotifyService()
    ctx.stocks = StockService()
    ctx.weather = WeatherService()
    ctx.clash = ClashService()
    ctx.translate = TranslateService()
    ctx.lyrics = LyricsService()
    ctx.clipboard = ClipboardService()
    ctx.mailcheck = MailCheckService()
    ctx.wireless = WirelessService()
    ctx.bluetooth = BluetoothService()
    ctx.wifi = WifiService()
    ctx.focus = FocusService()
    ctx.todo = TodoService()
    ctx.schedule = ScheduleService()
    ctx.camera = CameraMonitorService()
    ctx.perf = PerfService()
    if cfg.get("island.show_perf", False):
        ctx.perf.watching = 1        # 收起态要显示性能：按 1 秒采样
    from .live.service import LiveService
    ctx.live = LiveService()
    from .learn.service import LearnService
    ctx.learn = LearnService()
    ctx.actions = Actions(ctx)
    ctx.notify.opener = lambda path: ctx.windows.open_or_focus(path)
    ctx.notify.windows = ctx.windows          # 点消息卡片时用来定位并激活聊天窗口
    ctx.windows.notice.connect(lambda t: ctx.island and ctx.island.activity({"glyph": _G().MESSAGE, "title": t}, 5.0))
    ctx.island = None
    ctx._last_cover = None

    def _make_home():
        from .ui.pages.home import HomePage
        return HomePage(ctx)

    def _make_launch():
        from .ui.pages.launch import LaunchPage
        return LaunchPage(ctx)

    def _make_focus():
        from .ui.pages.focus import FocusPage
        return FocusPage(ctx)

    def _make_msg():
        from .ui.pages.home import MessagesPage
        return MessagesPage(ctx)

    def _make_stock():
        from .ui.pages.info import StocksPage
        return StocksPage(ctx)

    def _init_stock(pg):
        if ctx.stocks.last:
            pg.set_data(ctx.stocks.last)

    def _make_weather():
        from .ui.pages.info import WeatherPage
        return WeatherPage(ctx)

    def _init_weather(pg):
        if ctx.weather.cities_data:
            pg.set_cities(list(ctx.weather.cities_data))
        elif ctx.weather.last:
            pg.set_data(ctx.weather.last)

    def _make_ctl():
        from .ui.pages.system import ControlsPage
        return ControlsPage(ctx)

    def _init_ctl(pg):
        pg.set_volume(ctx.audio.volume(), ctx.audio.muted())
        if ctx.brightness.monitors:
            pg.set_brightness([{"id": m["id"], "name": m["name"], "brightness": m["brightness"]}
                               for m in ctx.brightness.monitors])
        pg.set_radio(ctx.radio.state)
        if ctx.clash.last:
            pg.set_clash(ctx.clash.last)

    def _make_clip():
        from .ui.pages.tools import ClipboardPage
        return ClipboardPage(ctx)

    def _make_trans():
        from .ui.pages.tools import TranslatePage
        return TranslatePage(ctx)

    def _make_usage():
        from .ui.pages.usage import UsagePage
        return UsagePage(ctx)

    def _make_perf():
        from .ui.pages.perf import PerfPage
        return PerfPage(ctx)

    from .ui.pages.perf import height_for_config as _perf_height

    def _make_todo():
        from .ui.pages.todo import TodoPage
        return TodoPage(ctx)

    def _make_schedule():
        from .ui.pages.schedule import SchedulePage
        return SchedulePage(ctx)

    MODE_UI = {"hover": (G.EYE, "悬停展开"), "always": (G.PIN, "常驻展开"), "never": (G.EYE_OFF, "长关")}

    def _apply_home_mode(home_pg, mode):
        if mode == "never":
            mode = "hover"
        g, label = MODE_UI.get(mode, MODE_UI["hover"])
        home_pg.a_pin.set_on(mode == "always", g, label)

    def _init_home(pg):
        pg.a_pin.clicked.connect(lambda: island.set_expand_mode("hover" if island.expand_mode() == "always" else "always"))
        pg.a_pt.clicked.connect(lambda: island.set_passthrough(not island.passthrough()))
        _apply_home_mode(pg, island.expand_mode())
        pg.a_pt.set_on(island.passthrough(), None, "可穿透")
        pg.set_muted(ctx.audio.muted())
        pg.a_live.set_on(ctx.live.running, None, "聆听中" if ctx.live.running else "实时字幕")
        pg.media.set_media(ctx.media.state)
        if ctx._last_cover is not None:
            pg.media.set_cover(ctx._last_cover)
        cam = getattr(ctx, "camera", None)
        if cam is not None:
            try:
                d = cam.last if hasattr(cam, "last") else cam.snapshot()
                if d:
                    pg.set_camera(d)
            except Exception:
                pass

    pages = [
        LazyPage("home", G.HOME, "主页", 176, _make_home, _init_home),
        LazyPage("launch", G.APPS, "快速启动", 240, _make_launch),
        LazyPage("focus", G.TIMER, "专注", 232, _make_focus),
        LazyPage("msg", G.MESSAGE, "消息", 270, _make_msg),
        LazyPage("stock", G.STOCK, "股票", 330, _make_stock, _init_stock),
        LazyPage("weather", G.CLOUD, "天气", 318, _make_weather, _init_weather),
        LazyPage("ctl", G.SLIDERS, "控制", 180, _make_ctl, _init_ctl),
        LazyPage("clip", G.CLIP, "剪贴板", 400 if ctx.clipboard.items() else 150, _make_clip),
        LazyPage("trans", G.TRANSLATE, "翻译", 330, _make_trans),
        LazyPage("usage", G.PULSE, "用量", 330, _make_usage),
        LazyPage("perf", G.CPU, "性能", _perf_height(), _make_perf),
        LazyPage("todo", G.TASKS, "待办", 300, _make_todo),
        LazyPage("schedule", G.CALENDAR, "日程", 453, _make_schedule),
    ]
    ctx.pages = {p.key: p for p in pages}
    P = ctx.pages

    def peak():
        try:
            return ctx.audio.peak()
        except Exception:  # noqa: BLE001
            return 0.0

    island = Island(pages, peak_fn=peak)
    ctx.island = island
    compact = island.compact

    # ---------------- 媒体 ----------------
    media_st = {"key": None, "lyr": None, "prev_view": None, "playing": False}
    back_timer = QtCore.QTimer(app, singleShot=True, interval=8000)

    def update_lyrics(m):
        k = ctx.lyrics.key(m) if m.get("title") else None
        if k != media_st["lyr"]:
            media_st["lyr"] = k
            compact.set_lyrics(None)
        if k:
            lyr = ctx.lyrics.get(m)
            if lyr is not None and compact.lyrics is not lyr:
                compact.set_lyrics(lyr)

    def on_lyrics_ready(k):
        if k == media_st["lyr"]:
            update_lyrics(compact.media)
            island._kick()
    ctx.lyrics.ready.connect(on_lyrics_ready)

    def back_to_view():
        # 暂停一段时间后回到原来的收起视图（时间天气 / 小形象）
        if not compact.playing() and media_st["prev_view"] and compact.view == "music":
            compact.set_view(media_st["prev_view"])
            island._kick()
        media_st["prev_view"] = None
    back_timer.timeout.connect(back_to_view)

    def on_media(m):
        compact.set_media(m)
        if P["home"].inner is not None:
            P["home"].inner.media.set_media(m)
        update_lyrics(m)
        playing = bool(m.get("playing") and m.get("title"))
        key = (m.get("app_id"), m.get("title"), m.get("artist"))
        if cfg.get("media.auto_show", True):
            if playing and (not media_st["playing"] or key != media_st["key"]):
                back_timer.stop()
                if compact.view in ("clock", "pet"):
                    media_st["prev_view"] = compact.view
                    compact.set_view("music")
            elif not playing and media_st["playing"] and media_st["prev_view"]:
                back_timer.start()
        media_st["playing"], media_st["key"] = playing, key
        island._kick()
    ctx.media.changed.connect(on_media)

    def on_cover(img):
        ctx._last_cover = img
        compact.set_cover(img)
        if P["home"].inner is not None:
            P["home"].inner.media.set_cover(img)
        island._kick()
    ctx.media.cover_changed.connect(on_cover)

    # ---------------- 音量（外部改动也弹出提示，像手机一样） ----------------
    vol_state = {"init": True, "last": None}

    def on_volume(v, muted):
        if P["ctl"].inner is not None:
            P["ctl"].inner.set_volume(v, muted)
        if P["home"].inner is not None and hasattr(P["home"].inner, "set_muted"):
            P["home"].inner.set_muted(muted)
        key = (round(v, 3), muted)
        if vol_state["init"]:
            vol_state["init"] = False
        elif key != vol_state["last"] and not island.expanded:
            act = {"type": "volume", "glyph": G.MUTE if muted else G.VOLUME, "value": v, "muted": muted}
            if compact.activity and compact.activity.get("type") == "volume":
                compact.update_activity(**act, until=time.monotonic() + 1.8)
            else:
                island.activity(act, 1.8)
            island._kick()
        vol_state["last"] = key
    ctx.audio.volume_changed.connect(on_volume)
    compact.set_view(cfg.get("island.compact_default_view", cfg.get("island.compact_view", "clock")) or "clock")

    def on_wheel(d):
        v = compact.cycle_view(d)
        cfg.set("island.compact_view", v)
        island._kick()
    island.wheel_compact.connect(on_wheel)
    ctx.brightness.changed.connect(lambda mons: P["ctl"].inner.set_brightness(mons) if P["ctl"].inner is not None else None)
    ctx.radio.changed.connect(lambda d: P["ctl"].inner.set_radio(d) if P["ctl"].inner is not None else None)

    # ---------------- Clash ----------------
    clash_state = {"mode": None}

    def on_clash(d):
        if P["ctl"].inner is not None:
            P["ctl"].inner.set_clash(d)
        m = d.get("mode")
        if d.get("ok") and clash_state["mode"] and m != clash_state["mode"] and not island.expanded:
            names = {"rule": "规则模式", "global": "全局模式", "direct": "直连模式"}
            island.activity({"glyph": G.GLOBE, "title": "Clash", "sub": names.get(m, m)}, 2.2)
        if d.get("ok"):
            clash_state["mode"] = m
    ctx.clash.updated.connect(on_clash)


    # ---------------- 消息提醒 ----------------
    def on_notified(n):
        kind = n.get("kind", "other")
        glyph = {"mail": G.MAIL, "qq": G.CHAT, "wechat": G.MESSAGE}.get(kind, G.BELL)
        sub = "新邮件" if kind == "mail" else (n.get("sender") or "新消息")
        compact.pet.react("surprise")
        island.activity({"glyph": glyph, "color": KIND_COLORS.get(kind, KIND_COLORS["other"]),
                         "title": n.get("name", kind), "sub": sub}, 4.0)
        if P["msg"].active and P["msg"].inner is not None:
            P["msg"].inner.refresh()

    def on_counts(c):
        compact.badges = dict(c)
        island.nav.set_badge("msg", sum(c.values()))
        if P["msg"].active and P["msg"].inner is not None:
            P["msg"].inner.refresh()
        island._kick()
    ctx.notify.notified.connect(on_notified)
    ctx.notify.counts_changed.connect(on_counts)
    island.flash.connect(ctx.notify.on_flash)
    ctx.mailcheck.new_mail.connect(lambda user, n: ctx.notify._emit(
        {"kind": "mail", "name": "邮件", "source": "imap", "time": time.time()}))

    def on_verify_code(code, subj):
        from .ui.theme import KIND_COLORS
        if cfg.get("mail.auto_copy_code", True):
            QtGui.QGuiApplication.clipboard().setText(code)
            sub = "已复制到剪贴板，直接粘贴"
        else:
            sub = subj or "验证码"
        island.activity({"glyph": G.MAIL, "color": KIND_COLORS.get("mail"),
                         "title": f"验证码 {code}", "sub": sub}, 6.0)
    ctx.mailcheck.verification_code.connect(on_verify_code)

    # ---------------- 股票 ----------------
    ctx.stocks.updated.connect(lambda d: P["stock"].inner.set_data(d) if P["stock"].inner is not None else None)

    def on_stock_alert(a):
        pct = a.get("pct") or 0
        col = theme.up() if pct > 0 else theme.down()
        island.activity({"glyph": G.STOCK, "color": col, "title": a.get("name", a.get("code", "")),
                         "sub": a.get("text", ""), "sub_color": col}, 5.0)
    ctx.stocks.alert.connect(on_stock_alert)

    # ---------------- 天气 ----------------
    def on_weather(d):
        if P["weather"].inner is not None:
            P["weather"].inner.set_data(d)
        if d.get("ok") or d.get("temp") is not None:
            g, fam = weather_glyph(d.get("icon"))
            compact.weather = (g, f"{round(d.get('temp', 0))}°", fam)
        island._kick()
    ctx.weather.updated.connect(on_weather)

    # ---------------- 翻译 ----------------
    ctx.translate.finished.connect(ctx.actions.on_translated)
    ctx.translate.failed.connect(ctx.actions.on_trans_failed)

    # ---------------- 实时字幕：收起态显示最新一句 ----------------
    # 收起态两行显示：上面日语、下面中文；有人说话时优先显示，安静几秒后回到原视图（不打断音乐）
    sub_st = {"sid": None}

    def on_partial(jp):
        if jp:
            compact.set_sub(jp=jp)
            island._kick()

    def on_segment(sid, jp):
        if sid != sub_st["sid"]:
            sub_st["sid"] = sid
        compact.set_sub(jp=jp)
        island._kick()

    def on_zh(sid, zh):
        if zh:
            compact.set_sub(zh=zh)
            island._kick()

    def on_running(on):
        compact.set_sub_running(on)
        if P["home"].inner is not None and hasattr(P["home"].inner, "a_live"):
            P["home"].inner.a_live.set_on(on, None, "聆听中" if on else "实时字幕")
        island._kick()
    ctx.live.partial.connect(on_partial)
    ctx.live.segment.connect(on_segment)
    ctx.live.live_zh.connect(on_zh)
    ctx.live.final_zh.connect(on_zh)
    ctx.live.running_changed.connect(on_running)
    island.play_pause_requested.connect(lambda: ctx.media.play_pause())
    ctx.learn.notice.connect(lambda t: island.activity({"glyph": _G().CHECK, "title": t}, 2.6))
    ctx.live.error.connect(lambda m: island.activity({"glyph": G.LIVE, "title": "实时字幕", "sub": m}, 4))

    # ---------------- 无线设备电量 & 专注/健康 ----------------
    def on_wireless(d):
        compact.wireless = d
        island._kick()

    def on_low_battery(dev):
        island.activity({"glyph": G.BATTERY, "color": theme.sem("danger"),
                         "title": f"{dev.get('name', '无线设备')} 电量低",
                         "sub": f"剩余 {dev.get('pct', 0)}%"}, 4.5)

    ctx.wireless.updated.connect(on_wireless)
    ctx.wireless.low_battery.connect(on_low_battery)

    def on_perf(st):
        # 收起态只有开了「显示性能」才画 CPU；否则别每秒把空闲帧率踢起来重绘
        if not cfg.get("island.show_perf", False):
            return
        compact.perf = st
        island._kick()
    ctx.perf.updated.connect(on_perf)

    # ---------------- 摄像头提醒 ----------------
    camera_st = {"in_use": False, "last_diag": None}

    def on_camera(d):
        if not isinstance(d, dict):
            return
        camera_st["last_diag"] = d
        state = d.get("state")
        in_use = state == "in_use"
        was_in_use = camera_st["in_use"]
        enabled = bool(cfg.get("camera.enabled", True))
        show_compact = bool(cfg.get("camera.show_in_compact", True))
        show_app = bool(cfg.get("camera.show_app_name", True))
        app_name = _cam_app(d) if show_app else ""
        # 收起态：正在使用（或使用后状态未知）时持续显示；检测不可用在设置/主页/诊断说明，不常驻打扰
        on = in_use or (state == "unknown" and was_in_use)
        if on and not enabled:
            on = False
        if on and not show_compact:
            on = False
        compact.set_camera(on, app_name, unknown=(not in_use))
        try:
            hp = P.get("home")
            if hp is not None and hp.inner is not None:
                hp.inner.set_camera(d)
        except Exception:  # noqa: BLE001
            pass
        if in_use and not was_in_use and enabled and bool(cfg.get("camera.notify_on_start", True)) and not show_compact:
            cnt = int(d.get("active_count") or 0)
            if app_name:
                sub = f"{app_name} 正在使用摄像头"
                if cnt > 1:
                    sub = f"{app_name} 等 {cnt} 个应用正在使用摄像头"
            else:
                sub = "有应用正在使用摄像头" if cnt <= 1 else f"有 {cnt} 个应用正在使用摄像头"
            island.activity({"glyph": G.CAMERA, "color": theme.sem("danger"),
                             "title": "摄像头正在使用", "sub": sub}, 4.0)
        camera_st["in_use"] = in_use
        island._kick()
    ctx.camera.changed.connect(on_camera)

    def on_focus_changed(d):
        # 健康检查每 15s 会带着 sit_seconds 变化重发一次；收起态只关心番茄钟，
        # 没有实际变化就不要 _kick，否则会周期性把空闲帧率拉回 60fps 造成 CPU 尖峰。
        key = (d.get("phase"), bool(d.get("running")), int(d.get("remaining_s") or 0),
               int(d.get("total_s") or 0))
        if getattr(compact, "_pomo_key", None) != key:
            compact._pomo_key = key
            compact.pomodoro = d
            island._kick()

    def on_pomo_alert(a):
        col = theme.sem("danger") if a.get("phase") == "focus" else theme.sem("ok")
        island.activity({"glyph": G.TIMER, "color": col, "title": a.get("title", ""), "sub": a.get("sub", "")}, 5.0)

    def on_health_alert(a):
        col = theme.sem("info") if a.get("kind") == "water" else theme.sem("warn")
        island.activity({"glyph": G.CLOCK, "color": col, "title": a.get("title", ""), "sub": a.get("sub", "")}, 5.5)

    ctx.focus.changed.connect(on_focus_changed)
    ctx.focus.pomodoro_alert.connect(on_pomo_alert)
    ctx.focus.health_alert.connect(on_health_alert)

    # 待办 ↔ 专注轻量联动：专注结束由用户确认后标记关联待办完成；结束展示本轮结果
    ctx.focus.todo_done_requested.connect(lambda tid: ctx.todo.set_done(tid, True) if tid else None)

    def on_session_finished(res):
        if not isinstance(res, dict):
            return
        mins = max(1, int(round(float(res.get("focus_s") or 0) / 60.0)))
        sub = f"专注 {mins} 分钟"
        if res.get("todo_text"):
            sub += f" · 关联待办：{res['todo_text'][:24]}"
        island.activity({"glyph": G.TIMER, "color": theme.sem("ok"), "title": "本次专注完成", "sub": sub}, 3.2)

    ctx.focus.session_finished.connect(on_session_finished)

    def on_todo_reminder(a):
        island.activity({"glyph": G.TASKS, "color": theme.sem("warn"),
                         "title": a.get("title", ""), "sub": a.get("sub", "")}, 5.5)

    def on_schedule_reminder(a):
        island.activity({"glyph": G.CALENDAR, "color": theme.sem("purple"),
                         "title": a.get("title", ""), "sub": a.get("sub", "")}, 5.5)

    ctx.todo.reminder.connect(on_todo_reminder)
    ctx.schedule.reminder.connect(on_schedule_reminder)

    # ---------------- 热键 ----------------
    def on_hotkey(name):
        if name == "toggle":
            island.toggle()
        elif name == "translate":
            ctx.actions.translate_clipboard()
        elif name == "clipboard":
            island.toggle("clip")
    island.hotkey.connect(on_hotkey)

    # ---------------- 菜单 / 托盘 ----------------
    def apply_pages():
        island.refresh_pages()
        if "stock" in island.nav.keys():
            ctx.stocks.start()
        else:
            ctx.stocks.stop()

    def set_page_enabled(key, enabled):
        hidden = list(cfg.get("island.hidden_pages") or [])
        if enabled:
            hidden = [k for k in hidden if k != key]
        elif key not in hidden:
            hidden.append(key)
        cfg.set("island.hidden_pages", hidden)
        if key == "stock":
            apply_pages()
        else:
            island.refresh_pages()

    def reload_cfg():
        cfg.load()
        apply_pages()
        apply_mode(cfg.get("island.theme", "auto"))
        island.register_hotkeys()
        if P["launch"].inner is not None:
            P["launch"].inner.build_launcher()
        ctx.dock.rebuild()
        ctx.focus.reload_durations()
        ctx.weather.refresh()
        ctx.wireless.refresh()
        island.activity({"glyph": G.CHECK, "title": "配置已重新加载"}, 1.8)

    settings_win = {"w": None}

    def _slog(msg: str):
        """设置窗口相关诊断：直接写 data\\settings_debug.log，窗口隐藏启动时 print 会丢。"""
        try:
            import datetime
            p = DATA_DIR / "settings_debug.log"
            p.parent.mkdir(parents=True, exist_ok=True)
            if p.exists() and p.stat().st_size > 200_000:   # 只留最近一段，别无限长
                p.write_text("", encoding="utf-8")
            with open(p, "a", encoding="utf-8") as f:
                f.write(f"{datetime.datetime.now():%m-%d %H:%M:%S} {msg}\n")
        except Exception:                       # noqa: BLE001
            pass

    def open_settings(tab: str = "general"):
        _slog(f"open_settings({tab}) 请求")
        try:
            _open_settings(tab)
            _slog("open_settings 返回成功")
        except Exception:                       # 设置窗口建不起来时至少留个现场，别静默失效
            import traceback
            tb = traceback.format_exc()
            traceback.print_exc()
            _slog("open_settings 抛异常：\n" + tb)

    def _open_settings(tab: str = "general"):
        w = settings_win["w"]
        _slog(f"  当前缓存窗口 = {w!r}")
        if w is not None:
            try:
                # 旧窗口若已被 Qt 销毁（WA_DeleteOnClose），这里会抛 RuntimeError，
                # 老代码就是这样"默默打不开设置"的，兜住它重建一个。
                w.select_tab(tab)
                w.showNormal()
                w.raise_()
                w.activateWindow()
                _force_front(w)
                _slog(f"  复用旧窗口 可见={w.isVisible()} 尺寸={w.width()}x{w.height()}")
                return
            except RuntimeError:
                settings_win["w"] = None
                w = None
                _slog("  旧窗口已销毁，重建")
        from .ui.settings import SettingsWindow
        w = SettingsWindow(ctx, {
            "autostart_enabled": autostart_enabled,
            "set_autostart": set_autostart,
            "reload_cfg": reload_cfg,
            "set_page_enabled": set_page_enabled,
        })
        _slog("  窗口对象已创建")
        w.select_tab(tab)
        # 位置：优先用上次关闭时的位置；没有记录或落在屏幕外就居中到光标所在屏
        pos = cfg.get("ui.settings_pos")
        placed = False
        if isinstance(pos, (list, tuple)) and len(pos) == 2:
            try:
                w.move(int(pos[0]), int(pos[1]))
                placed = True
            except Exception:               # noqa: BLE001
                placed = False
        if not placed:
            _center_on_cursor_screen(w)
        _clamp_on_screen(w)

        def _on_closed(win=w):
            settings_win["w"] = None
            try:
                cfg.set("ui.settings_pos", [win.x(), win.y()], save=False)
            except Exception:               # noqa: BLE001
                pass

        w.closed.connect(_on_closed)
        settings_win["w"] = w
        w.show()
        w.raise_()
        w.activateWindow()
        _force_front(w)
        _slog(f"  show 后 可见={w.isVisible()} 尺寸={w.width()}x{w.height()} "
              f"位置={w.x()},{w.y()} hwnd={int(w.winId())}")

    def _center_on_cursor_screen(win):
        """居中到鼠标所在的显示器（不是主屏），避免在双屏/大屏上弹到看不见的角落。"""
        try:
            scr = QtGui.QGuiApplication.screenAt(QtGui.QCursor.pos()) or \
                QtGui.QGuiApplication.primaryScreen()
            if scr is None:
                return
            a = scr.availableGeometry()
            win.move(a.left() + (a.width() - win.width()) // 2,
                     a.top() + max(0, (a.height() - win.height()) // 3))
        except Exception:                   # noqa: BLE001
            pass

    def _clamp_on_screen(win):
        """记录的位置如果已经跑到屏幕外（拔掉副屏、改分辨率），拉回可用区域。"""
        try:
            scr = win.screen() or QtGui.QGuiApplication.primaryScreen()
            if scr is None:
                return
            a = scr.availableGeometry()
            g = win.frameGeometry()
            inter = a.intersected(g)
            if g.width() <= 0 or g.height() <= 0:
                return
            if inter.width() * inter.height() < g.width() * g.height() * 0.35:
                win.move(a.left() + (a.width() - win.width()) // 2,
                         a.top() + max(0, (a.height() - win.height()) // 3))
        except Exception:                   # noqa: BLE001
            pass

    def _force_front(win):
        """把设置窗口真正顶到最前。

        之前只做 TOPMOST → NOTOPMOST + SetForegroundWindow，遇到前台锁（游戏、全屏视频、
        另一个应用正在抢焦点）时 SetForegroundWindow 会被 Windows 静默拒绝，窗口就"看不见"。
        现在：AttachThreadInput 解锁前台 → 置前 → 保持置顶 1.5s 再撤，确保用户一定能看到。
        """
        try:
            import ctypes
            u = ctypes.windll.user32
            k = ctypes.windll.kernel32
            hwnd = int(win.winId())
            flags = 0x0001 | 0x0002 | 0x0040      # NOSIZE | NOMOVE | SHOWWINDOW
            u.ShowWindow(hwnd, 9)                 # SW_RESTORE（最小化过也能拉回来）
            fg = u.GetForegroundWindow()
            tid_fg = u.GetWindowThreadProcessId(fg, None) if fg else 0
            tid_me = k.GetCurrentThreadId()
            if tid_fg and tid_fg != tid_me:
                if u.AttachThreadInput(tid_fg, tid_me, True):
                    u.SetForegroundWindow(hwnd)
                    u.AttachThreadInput(tid_fg, tid_me, False)
            else:
                u.SetForegroundWindow(hwnd)
            u.BringWindowToTop(hwnd)
            # 短暂置顶：压在游戏 / 最大化窗口之上；1.5 秒后自动撤销，不长期遮挡
            u.SetWindowPos(hwnd, -1, 0, 0, 0, 0, flags)   # HWND_TOPMOST

            def _un_top(h=hwnd):
                try:
                    if u.IsWindow(h):
                        u.SetWindowPos(h, -2, 0, 0, 0, 0, flags)   # HWND_NOTOPMOST
                except Exception:             # noqa: BLE001
                    pass

            QtCore.QTimer.singleShot(1500, _un_top)
        except Exception:                       # noqa: BLE001
            pass

    def quit_app():
        """托盘 / IPC 退出入口：先保存配置、隐藏界面，再兜底强制结束进程，避免清理阶段卡住导致退不掉。"""
        if getattr(app, "_wisland_quitting", False):
            return
        app._wisland_quitting = True
        _slog("退出请求：开始关闭")
        try:
            cfg.save()
        except Exception:                         # noqa: BLE001
            pass
        for obj, fn in ((island, "hide"), (ctx.dock, "close")):
            try:
                getattr(obj, fn)()
            except Exception:                     # noqa: BLE001
                pass
        try:
            tr = globals().get("_WISLAND_TRAY") or locals().get("tray")
            if tr is not None:
                tr.hide()
                tr.setVisible(False)
        except Exception:                         # noqa: BLE001
            pass
        try:
            for w in list(app.topLevelWidgets()):
                try:
                    w.hide()
                except Exception:                 # noqa: BLE001
                    pass
        except Exception:                         # noqa: BLE001
            pass

        def _watchdog():
            time.sleep(2.0)
            try:
                with open(DATA_DIR / "settings_debug.log", "a", encoding="utf-8") as f:
                    f.write(time.strftime("%m-%d %H:%M:%S") + " 退出超时，强制结束进程\n")
            except Exception:                     # noqa: BLE001
                pass
            os._exit(0)

        threading.Thread(target=_watchdog, name="wisland-quit-watchdog", daemon=True).start()
        try:
            QtCore.QTimer.singleShot(0, app.quit)
        except Exception:                         # noqa: BLE001
            os._exit(0)

    # ---- 单实例 IPC：用户再次双击桌面图标时，不新起进程，而是让这个实例打开设置 ----
    try:
        from PySide6.QtNetwork import QLocalServer
        global _SINGLE_SERVER
        QLocalServer.removeServer(SINGLE_KEY)
        _SINGLE_SERVER = QLocalServer()
        if _SINGLE_SERVER.listen(SINGLE_KEY):
            def _on_ipc():
                while _SINGLE_SERVER.hasPendingConnections():
                    c = _SINGLE_SERVER.nextPendingConnection()
                    try:
                        c.waitForReadyRead(400)
                        msg = bytes(c.readAll()).decode("utf-8", "ignore").strip()
                    except Exception:               # noqa: BLE001
                        msg = ""
                    try:
                        c.disconnectFromServer()
                    except Exception:               # noqa: BLE001
                        pass
                    _slog(f"IPC 收到: {msg!r}")
                    if "settings" in msg:
                        open_settings("general")
                    elif "toggle" in msg:
                        island.toggle()
                    elif "quit" in msg:
                        QtCore.QTimer.singleShot(0, quit_app)
            _SINGLE_SERVER.newConnection.connect(_on_ipc)
            _slog("单实例 IPC 已就绪")
        else:
            _slog("单实例 IPC 监听失败：" + _SINGLE_SERVER.errorString())
    except Exception as _e:                         # noqa: BLE001
        _slog(f"单实例 IPC 初始化失败：{_e!r}")

    def build_menu(menu: QtWidgets.QMenu):
        menu.addAction("打开设置…").triggered.connect(lambda: open_settings("general"))
        pm = menu.addMenu("显示页面")
        for page in pages:
            if page.key != "home":
                action = pm.addAction(page.title)
                action.setCheckable(True)
                action.setChecked(page.key in island.nav.keys())
                action.triggered.connect(lambda checked, k=page.key: set_page_enabled(k, checked))
        tm = menu.addMenu("主题")
        for mode, label in THEME_NAMES:
            a = tm.addAction(("✓  " if cfg.get("island.theme") == mode else "    ") + label)
            a.triggered.connect(lambda _=False, m=mode: (cfg.set("island.theme", m), apply_mode(m)))
        em = menu.addMenu("展开方式")
        for mode, label in (("hover", "悬停展开"), ("always", "常驻展开"), ("never", "长关")):
            a = em.addAction(("✓  " if island.expand_mode() == mode else "    ") + label)
            a.triggered.connect(lambda _=False, m=mode: island.set_expand_mode(m))
        a = menu.addAction("收起时显示极简细边")
        a.setCheckable(True)
        a.setChecked(island.edge_strip)
        a.triggered.connect(island.set_edge_strip)
        a = menu.addAction(("✓  " if island.passthrough() else "    ") + "可穿透")
        a.triggered.connect(lambda: island.set_passthrough(not island.passthrough()))
        a = menu.addAction(("✓  " if island.capture_visible() else "    ") + "参与截图")
        a.triggered.connect(lambda: island.set_capture_visible(not island.capture_visible()))
        a = menu.addAction(("✓  " if autostart_enabled() else "    ") + "开机自启")
        a.triggered.connect(lambda: set_autostart(not autostart_enabled()))
        menu.addAction("位置与停靠…").triggered.connect(lambda: open_settings("position"))
        menu.addAction("Dock 栏设置…").triggered.connect(lambda: open_settings("dock"))
        menu.addSeparator()
        menu.addAction("退出 灵动moss").triggered.connect(lambda _=False: quit_app())

    def show_menu(pos):
        from .ui.pages.system import styled_menu
        m = styled_menu(island)
        build_menu(m)
        island.locks.add("menu")
        m.aboutToHide.connect(lambda: island.locks.discard("menu"))
        m.popup(pos)
    island.menu_requested.connect(show_menu)
    # 导航：「主页」标签放在播放器封面正上方；主页无媒体时整组居中
    def nav_anchor():
        pg = P["home"].inner
        if pg is None:
            return None
        m = pg.anchor_widget() if hasattr(pg, "anchor_widget") else None
        if m is None or not m.isVisible() or m.width() < 10:
            return None
        g = m.mapToGlobal(QtCore.QPoint(m.width() // 2, 0))
        return island.nav.mapFromGlobal(g).x()
    island.nav.anchor_fn = nav_anchor

    # 主页的「保持展开」「可穿透」按钮（HomePage 懒加载后在 _init_home 里同步状态）
    def on_mode(mode):
        if P["home"].inner is not None:
            _apply_home_mode(P["home"].inner, mode)

    def on_pt(on):
        if P["home"].inner is not None and hasattr(P["home"].inner, "a_pt"):
            P["home"].inner.a_pt.set_on(on, None, "可穿透")
        if on:
            compact.set_view("pet")            # 穿透时直接显示小形象
            island._kick()
    island.mode_changed.connect(on_mode)
    island.passthrough_changed.connect(on_pt)
    if island.passthrough():
        compact.set_view("pet")
    ctx.open_settings = open_settings
    island.nav.add_right_button(G.GEAR, "设置", lambda: open_settings("general"))
    island.nav.right_buttons[-1].clicked.connect(island.clear_hint)   # 打开设置就收掉图标气泡

    # ---------------- 独立 Dock 栏（Nexus 风格快速启动） ----------------
    ctx.dock = DockBar(ctx)
    ctx.dock.settings_requested.connect(lambda: open_settings("dock"))
    if ctx.dock._enabled():
        ctx.dock.show()
        ctx.dock.apply_window_mode()
    # 灵动岛展开 / 收起时暂停 Dock 自动隐藏，避免两个窗口互相抢焦点
    island.expanded_changed.connect(lambda on: ctx.dock.set_island_expanded(on) if hasattr(ctx.dock, "set_island_expanded") else None)

    tray = QtWidgets.QSystemTrayIcon(QtGui.QIcon(app_icon()), app)
    global _WISLAND_TRAY
    _WISLAND_TRAY = tray
    tray.setToolTip("灵动moss 灵动岛")
    tmenu = QtWidgets.QMenu()
    def foreground_island():
        island.set_fullscreen_hidden(False)
        island.showNormal()
        island.expand()
        island.raise_()
        island.request_focus()

    def build_apps_menu(menu):
        import psutil
        menu.clear()
        windows = ctx.windows.list_windows()
        for window in windows:
            action = menu.addAction(window["title"].replace("&", "&&"))
            action.triggered.connect(lambda _, h=window["hwnd"]: ctx.windows.activate(h))
        visible = {w["exe"].lower() for w in windows}
        running = {(p.info["name"] or "").lower() for p in psutil.process_iter(["name"])}
        for exe in cfg.get("apps.restore_hotkey") or {}:
            if exe.lower() in running - visible:
                action = menu.addAction(exe)
                action.triggered.connect(lambda _, e=exe: ctx.windows.restore_running(e))
        if not menu.actions():
            menu.addAction("没有可唤醒的窗口").setEnabled(False)

    def build_tray_menu():
        tmenu.clear()
        tmenu.addAction("唤醒灵动岛").triggered.connect(foreground_island)
        tmenu.addAction("展开 / 收起").triggered.connect(lambda: island.toggle())
        apps_menu = tmenu.addMenu("唤醒应用窗口")
        apps_menu.aboutToShow.connect(lambda: build_apps_menu(apps_menu))
        build_menu(tmenu)

    tmenu.aboutToShow.connect(build_tray_menu)
    tray.setContextMenu(tmenu)

    try:
        _slog(f"启动 岛rect={island.geometry().getRect()} dpr={island.devicePixelRatioF():.3f} "
              f"屏幕={island.screen().geometry().getRect()} 可用={island.screen().availableGeometry().getRect()}")
    except Exception:                   # noqa: BLE001
        pass
    if cfg.get("ui.debug_open_settings"):
        QtCore.QTimer.singleShot(2500, lambda: open_settings("appearance"))

    def _tray_activated(reason):
        # 单击：展开 / 收起；双击：直接打开设置（齿轮被遮挡或岛没展开时的可靠入口）
        if reason == QtWidgets.QSystemTrayIcon.ActivationReason.DoubleClick:
            open_settings("general")
        elif reason == QtWidgets.QSystemTrayIcon.ActivationReason.Trigger:
            island.toggle()

    tray.activated.connect(_tray_activated)
    tray.setToolTip("灵动moss（双击托盘图标打开设置）")
    tray.show()

    # ---------------- 收起态：时间天气与小形象按间隔轮换 / 也可固定只显示其一 ----------------
    cycle_state = {"last": time.monotonic()}

    def _apply_always_view():
        if island.expanded or island.passthrough():
            return
        if cfg.get("island.always_show_pet", False):
            if compact.view != "pet":
                compact.set_view("pet")
                island._kick()
        elif cfg.get("island.always_show_info", False):
            if compact.view != "clock":
                compact.set_view("clock")
                island._kick()

    def auto_cycle():
        if island.expanded or island.passthrough():
            cycle_state["last"] = time.monotonic()
            return
        if cfg.get("island.always_show_pet", False) or cfg.get("island.always_show_info", False):
            cycle_state["last"] = time.monotonic()
            _apply_always_view()
            return
        if not compact.auto_cycle_enabled():
            cycle_state["last"] = time.monotonic()
            return
        cyc = int(cfg.get("island.auto_cycle_s", 30) or 0)
        if cyc <= 0:
            return
        if time.monotonic() - cycle_state["last"] < cyc:
            return
        cycle_state["last"] = time.monotonic()
        # 只轮播用户勾选的「可轮播内容」，默认 常驻信息 ↔ 小形象
        items = compact.cycle_items()
        if compact.view in items or len(items) > 1:
            compact.next_cycle_view()
            island._kick()

    # 每秒检查一次：设置里改周期间隔或“总是显示”选项后立即生效，无需重启
    cycle_timer = QtCore.QTimer(app, interval=1000, timeout=auto_cycle)
    cycle_timer.start()

    # ---------------- 全屏时隐藏 ----------------
    def check_fullscreen():
        if not cfg.get("island.hide_fullscreen", True):
            island.set_fullscreen_hidden(False)
            return
        try:
            island.set_fullscreen_hidden(ctx.windows.foreground_is_fullscreen(int(island.winId())))
        except Exception:  # noqa: BLE001
            pass
    fs_timer = QtCore.QTimer(app, interval=1000, timeout=check_fullscreen)

    # ---------------- 低频 GC：不再周期性强制裁剪 Working Set ----------------
    # 以前每 20 秒 SetProcessWorkingSetSize(-1,-1)+gc.collect()，会把活跃页面反复换出再换入，
    # 造成切换卡顿与页面错误抖动。改为 5 分钟在收起空闲时做一次普通垃圾回收。
    import gc as _gc

    def _periodic_gc():
        if island.expanded or compact.busy():
            return
        try:
            _gc.collect()
        except Exception:  # noqa: BLE001
            pass

    mem_timer = QtCore.QTimer(app, interval=300_000, timeout=_periodic_gc)
    mem_timer.start()

    # ---------------- 启动 ----------------
    def _auto_check_update():
        if not cfg.get("updates.auto_check", True):
            return
        from .services.updater import check_github_update
        def _on_upd(res: dict):
            if res.get("ok") and res.get("has_update"):
                island.activity({
                    "glyph": G.GEAR,
                    "title": f"发现新版本 {res.get('latest', '')}",
                    "sub": "前往 设置 → 关于与更新 下载",
                }, 6.0)
        bg.run_bg(check_github_update, on_done=_on_upd, on_error=lambda _e: None)

    QtCore.QTimer.singleShot(5000, _auto_check_update)

    def _maybe_onboard():
        try:
            from .ui.onboarding import maybe_show_onboarding
            maybe_show_onboarding(app, ctx, {
                "autostart_enabled": autostart_enabled,
                "set_autostart": set_autostart,
                "reload_cfg": reload_cfg,
            })
        except Exception:  # noqa: BLE001
            traceback.print_exc()

    # 首次启动轻量引导：只在全新配置（ui.onboarded=False）时出现，老配置升级自动跳过
    QtCore.QTimer.singleShot(700, _maybe_onboard)
    island.show()
    for s in (ctx.media, ctx.audio, ctx.brightness, ctx.radio, ctx.windows, ctx.notify,
              ctx.weather, ctx.clash, ctx.translate, ctx.clipboard, ctx.mailcheck, ctx.learn,
              ctx.wireless, ctx.focus, ctx.perf, ctx.todo, ctx.schedule, ctx.camera):
        try:
            if hasattr(s, "start"):
                s.start()
        except Exception:  # noqa: BLE001
            traceback.print_exc()
    if "stock" in island.nav.keys():
        ctx.stocks.start()
    fs_timer.start()

    def shutdown():
        try:
            cfg.save()
        except Exception:                         # noqa: BLE001
            pass
        try:
            if _SINGLE_SERVER is not None:
                _SINGLE_SERVER.close()
        except Exception:                         # noqa: BLE001
            pass
        try:
            if hasattr(ctx.live, "shutdown"):
                ctx.live.shutdown()
            else:
                ctx.live.stop(wait=True)
        except Exception:  # noqa: BLE001
            pass
        for s in (ctx.media, ctx.audio, ctx.brightness, ctx.radio, ctx.notify, ctx.stocks,
                  ctx.weather, ctx.clash, ctx.translate, ctx.clipboard, ctx.mailcheck, ctx.learn,
                  ctx.wireless, ctx.focus, ctx.perf, ctx.todo, ctx.schedule, ctx.camera):
            try:
                s.stop()
            except Exception:  # noqa: BLE001
                pass
        cfg.save()
        ctx.dock.close()
    app.aboutToQuit.connect(shutdown)
    return app.exec()
