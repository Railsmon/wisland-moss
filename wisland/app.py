# -*- coding: utf-8 -*-
"""wisland 入口：创建服务、页面、灵动岛，把信号连成"活动"提示。"""
from __future__ import annotations

import os
import sys
import threading
import time
import traceback
import json
import winreg
from types import SimpleNamespace

from PySide6 import QtCore, QtGui, QtWidgets

from .core import bg
from .core.config import CONFIG_PATH, DATA_DIR, ROOT, cfg, expand, diff_sections
from .core.lifecycle import (LifecycleManager, ResourceRegistry,
                             STOP_FIRST, STOP_NORMAL, STOP_LAST)

RUN_KEY = r"Software\Microsoft\Windows\CurrentVersion\Run"
# 单实例互斥体和 IPC 管道必须全局唯一且一一对应（不随安装目录/版本变化），
# 否则同一台电脑上复制一份目录或换一个安装路径就能同时跑两个实例、同时写同一份数据。
INSTANCE_ID = "WislandMoss_SingleInstance_v1"
MUTEX_NAME = "Local\\" + INSTANCE_ID
SINGLE_KEY = "wisland-moss-single-ipc"
IPC_COMMANDS = ("settings", "toggle", "quit")
IPC_PROTO = 1               # IPC 消息协议版本：字段结构变更时 +1，版本不符会明确拒绝而不是静默执行
_SINGLE_SERVER = None       # QLocalServer 必须保活，否则被 GC 后 IPC 就断了
_SINGLE_MUTEX = None        # Windows 命名互斥体：全局只允许一个实例
_QUIT_CLEANED = threading.Event()   # 退出清理跑完后置位：watchdog 靠它决定何时可以强退


def _live_pipe_sig() -> str | None:
    """实时字幕“流水线参数”签名：不含 live.overlay（悬浮字幕样式可热改，不应弹“需重开字幕”提示）。"""
    try:
        data = cfg.get("live") or {}
        core = {k: v for k, v in data.items() if k != "overlay"} if isinstance(data, dict) else data
        return json.dumps(core, sort_keys=True, ensure_ascii=False)
    except Exception:  # noqa: BLE001
        return None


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




def _ipc_request(cmd: str, rid: str = "") -> bytes:
    """客户端请求：一行 JSON（版本 + 命令 + 请求号）。旧客户端发的纯文本命令服务端仍兼容。"""
    return (json.dumps({"v": IPC_PROTO, "cmd": cmd, "id": rid}, ensure_ascii=False) + "\n").encode("utf-8")


def _ipc_reply(ok: bool, rid: str = "", reason: str = "", legacy: bool = False) -> bytes:
    """服务端应答。legacy=True 时回旧版纯文本 OK/ERR，保证旧客户端还能用。"""
    if legacy:
        return b"OK" if ok else b"ERR"
    payload = {"v": IPC_PROTO, "ok": bool(ok), "id": rid}
    if reason:
        payload["reason"] = reason
    return (json.dumps(payload, ensure_ascii=False) + "\n").encode("utf-8")


def _ipc_parse(payload: bytes) -> dict:
    """解析请求，返回 {cmd, id, proto, legacy, bad}；解析不出来时 cmd 为空。"""
    text = payload.decode("utf-8", "ignore").strip()
    if not text:
        return {"cmd": "", "id": "", "proto": 0, "legacy": True, "bad": False}
    first = text.splitlines()[0].strip()
    if not first.startswith("{"):
        return {"cmd": first.lower(), "id": "", "proto": 0, "legacy": True, "bad": False}
    try:
        obj = json.loads(first)
    except ValueError:
        return {"cmd": "", "id": "", "proto": 0, "legacy": False, "bad": True}
    if not isinstance(obj, dict):
        return {"cmd": "", "id": "", "proto": 0, "legacy": False, "bad": True}
    try:
        proto = int(obj.get("v") or 0)
    except (TypeError, ValueError):
        proto = 0
    return {"cmd": str(obj.get("cmd") or "").strip().lower(),
            "id": str(obj.get("id") or ""),
            "proto": proto, "legacy": False, "bad": False}


def _ipc_verdict(reply: bytes) -> str:
    """把应答判定成 "ok" / "err" / "unknown"，结构化 JSON 与旧版 OK/ERR 都认。"""
    for line in reply.decode("utf-8", "ignore").splitlines():
        line = line.strip()
        if not line:
            continue
        if line.startswith("{"):
            try:
                obj = json.loads(line)
            except ValueError:
                continue
            if isinstance(obj, dict) and isinstance(obj.get("ok"), bool):
                return "ok" if obj["ok"] else "err"
            continue
        if line == "OK":
            return "ok"
        if line == "ERR":
            return "err"
    return "unknown"


def _ipc_decide(req: dict) -> tuple[bool, str, str]:
    """根据解析结果决定是否执行，返回 (ok, reason, cmd)。与传输层解耦，便于单测。"""
    cmd = req.get("cmd") or ""
    if req.get("bad"):
        return False, "请求格式无法解析", cmd
    if not req.get("legacy") and int(req.get("proto") or 0) != IPC_PROTO:
        return False, f"协议版本不一致（本机 {IPC_PROTO}，对端 {req.get('proto')}），请重启一次再试", cmd
    if cmd not in IPC_COMMANDS:
        return False, "未知命令", cmd
    return True, "", cmd


def _send_to_running(cmd: str = "settings", key: str | None = None,
                     connect_ms: int = 500) -> bool:
    """把请求转交给已在运行的实例（再点一次桌面图标 = 让它打开设置，而不是静默退出）。

    协议：客户端发一行 JSON（v/cmd/id），服务端处理完回一行 JSON（v/ok/id[/reason]）。
    只有收到 ok=True 才算送达；版本不符、命令未知、超时都算失败，交给调用方决定是否提示。
    旧实例只会回纯文本 OK/ERR，这里同样识别，避免新旧版本混跑时完全失联。
    """
    try:
        from PySide6.QtNetwork import QLocalSocket
        rid = f"{os.getpid()}-{int(time.time() * 1000) % 100000}"
        payload = _ipc_request(cmd, rid)
        s = QLocalSocket()
        s.connectToServer(key or SINGLE_KEY)
        if not s.waitForConnected(connect_ms):
            return False
        if s.write(payload) != len(payload):
            s.abort()
            return False
        s.flush()
        if s.bytesToWrite() > 0:
            s.waitForBytesWritten(connect_ms)
        if s.bytesToWrite() > 0:
            s.abort()
            return False
        reply = b""
        deadline = time.monotonic() + max(0.4, connect_ms / 1000.0 * 2)
        while time.monotonic() < deadline:          # 等 ACK（服务端不读就不会有回复）
            left_ms = int(max(20, (deadline - time.monotonic()) * 1000))
            if s.waitForReadyRead(min(200, left_ms)):
                reply += bytes(s.readAll())
                if _ipc_verdict(reply) != "unknown":
                    break
        s.abort()
        verdict = _ipc_verdict(reply)
        if verdict == "ok":
            return True
        if verdict == "err":
            print(f"[single-instance] 旧实例拒绝了命令 {cmd!r}：{reply.decode('utf-8', 'ignore').strip()}",
                  flush=True)
            return False
        return False
    except Exception:  # noqa: BLE001
        return False


def _notify_already_running() -> None:
    msg = ("灵动moss 已经在运行，但旧实例没有响应。\n\n"
           "为避免重复启动导致配置/数据被两个进程同时写入，本次不再启动新实例。\n"
           "请在任务管理器中结束旧的 灵动moss（或 灵动moss.exe）进程后再试。")
    print("[single-instance] " + msg.replace("\n", " "), flush=True)
    if os.environ.get("WISLAND_NO_DIALOG"):
        return
    try:
        import ctypes
        ctypes.windll.user32.MessageBoxW(0, msg, "灵动moss", 0x30)  # MB_ICONWARNING
    except Exception:  # noqa: BLE001
        pass


def _pipe_exists(name: str) -> bool:
    """探测已有实例的命名管道（互斥体不可用时的兜底判重）。"""
    try:
        import ctypes
        from ctypes import wintypes
        k = ctypes.WinDLL("kernel32", use_last_error=True)
        k.CreateFileW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, ctypes.c_void_p,
                                  wintypes.DWORD, wintypes.DWORD, ctypes.c_void_p]
        k.CreateFileW.restype = ctypes.c_void_p
        k.CloseHandle.argtypes = [ctypes.c_void_p]
        INVALID = ctypes.c_void_p(-1).value
        h = k.CreateFileW("\\\\.\\pipe\\" + name, 0x40000000, 3, None, 3, 0, None)
        if h in (None, INVALID):
            return False
        k.CloseHandle(h)
        return True
    except Exception:  # noqa: BLE001
        return False


def _acquire_instance_mutex(name: str | None = None) -> bool:
    """全局单实例：重复启动只通知已有实例；旧实例无响应时明确提示并退出，绝不并行起第二个 GUI。"""
    global _SINGLE_MUTEX
    if os.name != "nt":
        return True
    import ctypes
    if _SINGLE_MUTEX:
        return True
    k = ctypes.WinDLL("kernel32", use_last_error=True)
    k.CreateMutexW.argtypes = [ctypes.c_void_p, ctypes.c_bool, ctypes.c_wchar_p]
    k.CreateMutexW.restype = ctypes.c_void_p
    k.CloseHandle.argtypes = [ctypes.c_void_p]
    k.CloseHandle.restype = ctypes.c_bool
    err = 0
    for attempt in range(3):                       # 偶发的创建失败先重试，别急着放行
        try:
            ctypes.set_last_error(0)
            h = k.CreateMutexW(None, False, name or MUTEX_NAME)
            err = ctypes.get_last_error()
        except Exception as e:  # noqa: BLE001
            h, err = None, 0
            print(f"[single-instance] 互斥体调用异常：{type(e).__name__}（第 {attempt + 1} 次）", flush=True)
        if h:
            if err == 183:      # ERROR_ALREADY_EXISTS
                k.CloseHandle(h)
                return False
            _SINGLE_MUTEX = h
            return True
        time.sleep(0.1)
    # 互斥体实在不可用：改问已有实例的命名管道，能连上就说明已经有一个在跑（宁可不开，也不并行双实例）
    print(f"[single-instance] 创建互斥体失败（错误码 {err}），改用管道探测判重", flush=True)
    if _pipe_exists(SINGLE_KEY):
        return False
    return True


def _release_instance_mutex() -> None:
    global _SINGLE_MUTEX
    try:
        if _SINGLE_MUTEX and os.name == "nt":
            import ctypes
            k = ctypes.WinDLL("kernel32", use_last_error=True)
            k.CloseHandle.argtypes = [ctypes.c_void_p]
            k.CloseHandle(_SINGLE_MUTEX)
    except Exception:  # noqa: BLE001
        pass
    _SINGLE_MUTEX = None


def main():
    if not _acquire_instance_mutex():
        # 已有实例：优先让它打开设置；旧实例无响应也绝不并行再起一个实例
        for _ in range(4):
            if _send_to_running("settings"):
                print("灵动moss 已在运行，已通知它打开设置", flush=True)
                return 0
            time.sleep(0.35)
        _notify_already_running()
        return 2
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
    from .ui.subtitle_overlay import SubtitleOverlay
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
    ctx._live_cfg_sig = _live_pipe_sig()
    from .learn.service import LearnService
    ctx.learn = LearnService()

    # ---------------- 服务生命周期（A1）----------------
    # 一处登记：启动顺序 = 登记顺序，停机顺序 = stop_rank 升序（同级后登记的先进），
    # 每项单独计时、异常隔离、整体受预算约束。新增服务只在下面加一行，不要再改两处循环。
    life = LifecycleManager()
    RES = ResourceRegistry()                    # 大对象统一释放（A4）：Pipeline / 封面线程 / 背景采样
    ctx.life = life
    ctx.resources = RES
    LIFE_SPEC = (
        # 名字          对象               关心的配置段                          停机优先级  停机预算
        ("media",      ctx.media,         ("media", "island"),                  STOP_NORMAL, 3.0),
        ("audio",      ctx.audio,         ("island",),                          STOP_FIRST,  1.5),
        ("brightness", ctx.brightness,    ("brightness",),                      STOP_FIRST,  1.5),
        ("radio",      ctx.radio,         ("island",),                          STOP_FIRST,  1.5),
        ("windows",    ctx.windows,       ("apps",),                            STOP_FIRST,  1.5),
        ("notify",     ctx.notify,        ("notify",),                          STOP_FIRST,  2.0),
        ("weather",    ctx.weather,       ("weather",),                         STOP_FIRST,  1.5),
        ("clash",      ctx.clash,         ("clash",),                           STOP_FIRST,  1.5),
        ("translate",  ctx.translate,     ("translate",),                       STOP_NORMAL, 1.0),
        ("lyrics",     ctx.lyrics,        ("media",),                           STOP_NORMAL, 1.0),
        ("clipboard",  ctx.clipboard,     ("clipboard",),                       STOP_NORMAL, 1.0),
        ("mailcheck",  ctx.mailcheck,     ("mail",),                            STOP_FIRST,  1.5),
        ("learn",      ctx.learn,         ("learn",),                           STOP_LAST,   1.5),
        ("wireless",   ctx.wireless,      ("wireless",),                        STOP_FIRST,  1.5),
        ("focus",      ctx.focus,         ("focus", "health"),                  STOP_LAST,   1.5),
        ("perf",       ctx.perf,          ("island",),                          STOP_FIRST,  1.5),
        ("todo",       ctx.todo,          ("todo",),                            STOP_LAST,   1.0),
        ("schedule",   ctx.schedule,      ("schedule",),                        STOP_LAST,   1.0),
        ("camera",     ctx.camera,        ("camera",),                          STOP_FIRST,  1.5),
    )
    for _n, _o, _secs, _rank, _budget in LIFE_SPEC:
        life.register(_n, _o, sections=_secs, stop_rank=_rank, timeout=_budget)
    # 实时字幕按需启动，不参与开机启动；但必须参与停机（要等音频线程与模型释放）
    life.register("live", ctx.live, sections=("live",), stop_rank=STOP_FIRST, timeout=6.0,
                  start=None, stop=lambda: ctx.live.shutdown())
    # 股票页可能被隐藏，启动/停止由 apply_pages 控制；重载时只在运行中刷新
    life.register("stocks", ctx.stocks, sections=("stocks",), stop_rank=STOP_NORMAL, timeout=1.0,
                  start=None,
                  reload=lambda: ctx.stocks.refresh() if getattr(ctx.stocks, "_running", False) else None)
    ctx.live.bind_resources(RES)
    ctx.media.bind_resources(RES)
    applied = {"v": cfg.version(), "snap": cfg.snapshot()[1]}   # 上一次实际生效的配置快照（reload 对比用）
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
    # 置顶悬浮字幕：实时字幕翻译时把当前一句挂到所有窗口最前面（见 ui/subtitle_overlay.py）
    ctx.overlay = SubtitleOverlay(ctx)
    overlay = ctx.overlay
    # 背景采样线程也纳入统一资源表：退出时不用再记得单独停它
    RES.register("island.backdrop", lambda: island.backdrop.stop(), priority=10,
                 desc="毛玻璃背景采样")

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
    sub_st = {"sid": None, "moved": False}

    def on_partial(jp):
        if jp:
            # 上一句已经有结果了，又来新的草稿 = 下一句已经开始说：清掉上一句的旧译文，
            # 并告诉 on_zh「旧句的最终译文如果迟到，不要再盖到新句子上」。
            if sub_st["sid"] is not None and not sub_st["moved"]:
                sub_st["moved"] = True
                compact.set_sub(jp=jp, zh="")
                overlay.set_jp(jp, clear_zh=True)
            else:
                compact.set_sub(jp=jp)
                overlay.set_jp(jp)
            island._kick()

    def on_segment(sid, jp):
        if sid != sub_st["sid"]:
            sub_st["sid"] = sid
        sub_st["moved"] = False
        compact.set_sub(jp=jp)
        overlay.set_jp(jp)
        island._kick()

    def on_zh(sid, zh):
        if not zh:
            return
        # 实时草稿译文 sid 形如 "L数字"；整句译文 sid 是句子的 8 位 id
        if isinstance(sid, str) and not sid.startswith("L"):
            if sub_st["sid"] and sid != sub_st["sid"]:
                return      # 不是当前句子的最终译文（迟到的旧句），丢弃
            if sub_st["moved"]:
                return      # 新的一句已经开始说了，旧句最终译文迟到，别覆盖当前字幕
        compact.set_sub(zh=zh)
        overlay.set_zh(zh)
        island._kick()

    def on_running(on):
        compact.set_sub_running(on)
        overlay.set_running(on)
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
        app_name = ""  # 不显示占用摄像头的应用名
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

    def on_hotkeys_failed(failures):
        if not failures:
            return
        first = failures[0]
        more = f" 等 {len(failures)} 个" if len(failures) > 1 else ""
        island.activity({
            "glyph": G.GEAR,
            "color": theme.sem("warn"),
            "title": f"热键 {first['spec']} {first['reason']}{more}",
            "sub": "请在 设置 → 通用 → 全局快捷键 中更换组合键",
        }, 5.5)

    island.hotkeys_failed.connect(on_hotkeys_failed)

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
        # A2：拿上一次“实际生效”的快照做对比。不能拿 load() 前那一刻比——设置页通常先 cfg.set()
        # 再 reload，那种情况下前后快照相同，会导致改了设置却什么都不刷新。
        prev_snap = dict(applied["snap"]) if applied["snap"] is not None else None
        old_live = getattr(ctx, "_live_cfg_sig", None)
        cfg.load()
        ver, snap = cfg.snapshot()
        changed = diff_sections(prev_snap, snap) if prev_snap is not None else {"island"}
        applied["v"], applied["snap"] = ver, snap
        apply_pages()
        apply_mode(cfg.get("island.theme", "auto"))
        island.set_glass_enabled(bool(cfg.get("island.glass_enabled", True)), save=False)
        island.register_hotkeys()
        if P["launch"].inner is not None:
            P["launch"].inner.build_launcher()
        ctx.dock.rebuild()
        # 只通知真正变了的那几段对应的服务重读；没变的服务保持原样，不打断正在跑的任务
        life.reload(changed)
        if changed & {"focus", "health"}:
            try:
                ctx.focus.reload_durations()
            except Exception:  # noqa: BLE001
                traceback.print_exc()
        # 悬浮字幕样式热改：live.overlay 不参与“流水线参数”签名，改字号/字体/颜色不会触发需重开字幕的提示
        try:
            overlay.apply_cfg()
        except Exception:  # noqa: BLE001
            traceback.print_exc()
        live_sig = _live_pipe_sig()
        live_changed = old_live is not None and live_sig != old_live
        ctx._live_cfg_sig = live_sig
        if live_changed and getattr(ctx.live, "running", False):
            # 音频设备/采样、VAD、模型线程数等参数只在流水线启动时读取，运行中不能热替换
            island.activity({"glyph": G.GEAR, "color": theme.sem("warn"),
                             "title": "实时字幕设置已修改",
                             "sub": "当前字幕继续使用旧设置；停止后重新开启生效"}, 5.5)
        elif not changed:
            island.activity({"glyph": G.CHECK, "title": "配置没有变化"}, 1.5)
        elif live_changed:
            island.activity({"glyph": G.CHECK, "title": "配置已重新加载", "sub": "实时字幕新设置将在下次开启时生效"}, 1.8)
        else:
            island.activity({"glyph": G.CHECK, "title": "配置已重新加载",
                             "sub": f"更新了 {len(changed)} 组设置"}, 1.8)

    settings_win = {"w": None}

    def _slog(msg: str):
        """设置窗口相关诊断：直接写 data\\settings_debug.log，窗口隐藏启动时 print 会丢。"""
        try:
            import datetime
            p = DATA_DIR / "settings_debug.log"
            p.parent.mkdir(parents=True, exist_ok=True)
            if p.exists() and p.stat().st_size > 200_000:   # 只留最近一段，别无限长
                p.write_text("", encoding="utf-8")
            from .core.redact import redact
            with open(p, "a", encoding="utf-8") as f:
                f.write(f"{datetime.datetime.now():%m-%d %H:%M:%S} {redact(str(msg))}\n")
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
            # 6 秒硬退会抢在串行清理（保存配置 / 关服务 / 释放互斥体）中间，导致配置半截写盘。
            # 改成：等清理完成的信号；超时才强制退出，并在退出前把还在跑的线程栈写进日志便于排查。
            if _QUIT_CLEANED.wait(12.0):
                time.sleep(0.2)
                os._exit(0)
            try:
                import sys as _sys
                lines = [time.strftime("%m-%d %H:%M:%S") + " 退出超时，强制结束进程\n"]
                frames = _sys._current_frames()
                for th in threading.enumerate():
                    if th.name == "wisland-quit-watchdog":
                        continue
                    fr = frames.get(th.ident)
                    if fr is None:
                        continue
                    lines.append(f"--- 线程 {th.name} (daemon={th.daemon}) ---\n")
                    lines.extend(traceback.format_stack(fr)[-6:])
                with open(DATA_DIR / "settings_debug.log", "a", encoding="utf-8") as f:
                    f.write("".join(lines) + "\n")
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
        _ipc_conns: dict = {}                       # socket -> 状态（缓冲 / 是否已处理）

        def _ipc_handle(c, state):
            """命令真正执行；执行完回一个结构化 ACK，让发起方知道确实被处理了。

            请求：{"v":1,"cmd":"settings","id":"..."}；应答：{"v":1,"ok":true,"id":"..."}。
            旧客户端发纯文本命令，仍按旧格式回 OK/ERR；版本不符或命令未知会带回原因。
            """
            if state.get("done"):
                return
            state["done"] = True
            raw = bytes(state.get("buf") or b"")
            req = _ipc_parse(raw)
            cmd, rid, legacy = req["cmd"], req["id"], req["legacy"]
            _slog(f"IPC 收到: {raw[:120]!r} -> cmd={cmd!r} proto={req['proto']} legacy={legacy}")
            ok, reason, cmd = _ipc_decide(req)
            try:
                c.write(_ipc_reply(ok, rid, reason, legacy=legacy))
                c.flush()
            except Exception:                       # noqa: BLE001
                pass
            if not ok:
                _slog(f"IPC 拒绝：{reason or '未知命令'}")
                QtCore.QTimer.singleShot(120, lambda c=c: _ipc_close(c))
                return
            if cmd == "settings":
                open_settings("general")
            elif cmd == "toggle":
                island.toggle()
            elif cmd == "quit":
                QtCore.QTimer.singleShot(0, quit_app)
            QtCore.QTimer.singleShot(120, lambda c=c: _ipc_close(c))

        def _ipc_close(c):
            try:
                c.disconnectFromServer()
            except Exception:                       # noqa: BLE001
                pass
            _ipc_conns.pop(c, None)
            try:
                c.deleteLater()                     # 否则连接会一直挂在 server 下累积
            except Exception:                       # noqa: BLE001
                pass

        def _on_ipc():
            """非阻塞接收：用 readyRead 驱动，主线程不再同步等待客户端数据，避免界面卡顿。"""
            while _SINGLE_SERVER.hasPendingConnections():
                c = _SINGLE_SERVER.nextPendingConnection()
                if c is None:
                    return
                state = {"buf": b"", "done": False}
                _ipc_conns[c] = state

                def _read(c=c, state=state):
                    try:
                        data = bytes(c.readAll())
                    except Exception:               # noqa: BLE001
                        data = b""
                    if data:
                        state["buf"] += data
                        buf = state["buf"].strip()
                        # JSON 请求可能被拆成几段到达：没收完整就等下一次 readyRead / 600ms 兜底
                        if buf.startswith(b"{") and b"\n" not in state["buf"] and not buf.endswith(b"}"):
                            return
                        _ipc_handle(c, state)       # 收齐一次命令即可执行
                    elif state.get("done"):
                        _ipc_close(c)

                c.readyRead.connect(_read)
                c.disconnected.connect(lambda c=c: _ipc_close(c))
                # 兜底：客户端只发不收 / 迟到的数据，600ms 后按已收到的内容处理
                QtCore.QTimer.singleShot(600, lambda c=c, state=state: _ipc_handle(c, state))
                if c.bytesAvailable():
                    _read()

        listen_ok = False
        for _attempt in range(3):
            try:
                QLocalServer.removeServer(SINGLE_KEY)
                _SINGLE_SERVER = QLocalServer()
                if _SINGLE_SERVER.listen(SINGLE_KEY):
                    listen_ok = True
                    break
                _slog(f"单实例 IPC 监听失败（第 {_attempt + 1} 次）：" + _SINGLE_SERVER.errorString())
                _SINGLE_SERVER.close()
            except Exception as _ie:                    # noqa: BLE001
                _slog(f"单实例 IPC 监听异常（第 {_attempt + 1} 次）：{_ie!r}")
            time.sleep(0.15)
        if listen_ok:
            _SINGLE_SERVER.newConnection.connect(_on_ipc)
            _slog("单实例 IPC 已就绪")
        else:
            # 监听失败不能只写日志：用户会以为"再点一次图标"能唤起本实例，实际会走到"旧实例无响应"
            err = ""
            try:
                err = _SINGLE_SERVER.errorString()
            except Exception:                           # noqa: BLE001
                pass
            _slog("单实例 IPC 最终不可用：" + (err or "未知原因"))
            try:
                island.activity({"glyph": G.GEAR, "color": theme.sem("warn"),
                                 "title": "单实例通信未建立",
                                 "sub": "再次启动可能提示旧实例无响应，建议重启一次"}, 8.0)
            except Exception:                           # noqa: BLE001
                pass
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
    # 悬浮字幕右键菜单 →「字幕字体与颜色…」直接打开 翻译与代理 设置页
    overlay.settings_requested.connect(lambda: open_settings("trans_net"))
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
    # 之前是 1s 轮询直接 set_fullscreen_hidden(判断结果)：Alt+Tab 切换器、任务视图、开始菜单这些
    # 瞬间铺满屏幕的系统界面被当成全屏应用，切一次窗口岛就藏一下又冒出来（在浏览器和桌面之间交接时尤其明显）。
    # 现在：① system.foreground_is_fullscreen 里排除过渡界面 / 工具窗口 / 外壳进程；
    #      ② 这里再做去抖：全屏要连续保持 FS_CONFIRM_S 才隐藏，退出全屏也要确认一小会儿才显示。
    FS_CONFIRM_S = 0.25
    fs_probe = {"full": None, "since": 0.0}

    def check_fullscreen():
        if not cfg.get("island.hide_fullscreen", True):
            fs_probe["full"] = None
            if getattr(island, "_fs_hidden", False):
                island.set_fullscreen_hidden(False)
            return
        try:
            full = bool(ctx.windows.foreground_is_fullscreen(int(island.winId())))
        except Exception:  # noqa: BLE001
            return
        now = time.monotonic()
        if fs_probe["full"] is None or full != fs_probe["full"]:
            fs_probe["full"] = full
            fs_probe["since"] = now
            return
        if now - fs_probe["since"] < FS_CONFIRM_S:
            return
        hidden = bool(getattr(island, "_fs_hidden", False))
        if full and not hidden:
            island.set_fullscreen_hidden(True)
        elif not full and hidden:
            island.set_fullscreen_hidden(False)
    fs_timer = QtCore.QTimer(app, interval=120, timeout=check_fullscreen)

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
        bg.run_bg(check_github_update, on_done=_on_upd, on_error=lambda _e: None, kind="net")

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
    # 统一启动：顺序、计时、失败隔离都在 LifecycleManager 里，单个服务报错不再中断其余服务
    life.start_all()
    if "stock" in island.nav.keys():
        ctx.stocks.start()          # 股票页可隐藏，由 apply_pages 控制启停，不进 start_all
    fs_timer.start()

    def shutdown():
        app._wisland_shutting_down = True
        t_begin = time.monotonic()
        try:
            if _SINGLE_SERVER is not None:
                _SINGLE_SERVER.close()
        except Exception:                         # noqa: BLE001
            pass
        try:
            cfg.save()
        except Exception:                         # noqa: BLE001
            traceback.print_exc()
        # 先停后台任务池（拒绝新任务/取消排队任务）——服务停止时不能再派新活
        try:
            bg.shutdown(wait=False)
        except Exception:  # noqa: BLE001
            pass
        # 统一停机：固定顺序（数据源先停、状态落盘最后）、逐项计时、整体 7 秒预算。
        # 某个服务卡住只会记录并跳过剩余项，不会再把整个退出拖进 watchdog 的强杀路径。
        try:
            life.stop_all(budget=7.0)
        except Exception:  # noqa: BLE001
            traceback.print_exc()
        # 大对象兜底释放（A4）：正常路径下服务自己已经注销，这里只捡漏
        try:
            left = RES.keys()
            if left:
                _slog("退出时仍有未释放的大对象：" + "、".join(left))
            RES.release_all(budget=4.0)
        except Exception:  # noqa: BLE001
            traceback.print_exc()
        try:
            cfg.save()
        except Exception:  # noqa: BLE001
            traceback.print_exc()
        try:
            ctx.dock.close()
        except Exception:  # noqa: BLE001
            pass
        try:
            overlay.close()
        except Exception:  # noqa: BLE001
            pass
        try:
            island.unregister_hotkeys()
        except Exception:  # noqa: BLE001
            pass
        try:
            bg.wait_idle(1.5)                    # 给仍在写的后台任务一点收尾时间
        except Exception:  # noqa: BLE001
            pass
        _release_instance_mutex()
        try:
            done = [r for r in life.last_stop_report if not r.get("skipped")]
            skipped = [r["name"] for r in life.last_stop_report if r.get("skipped")]
            _slog(f"退出收尾总耗时 {(time.monotonic() - t_begin) * 1000:.0f}ms，停止 {len(done)} 项"
                  + (f"，超预算跳过：{'、'.join(skipped)}" if skipped else ""))
        except Exception:                         # noqa: BLE001
            pass
        _QUIT_CLEANED.set()                      # 清理完成：watchdog 可以立刻退出进程了
    app.aboutToQuit.connect(shutdown)
    return app.exec()
