# -*- coding: utf-8 -*-
"""媒体会话：Windows GlobalSystemMediaTransportControls（SMTC）。

所有 WinRT 调用都在一个专用 asyncio 线程中执行；信号从该线程发出（Qt 自动排队到主线程）。
"""
from __future__ import annotations

import asyncio
import ctypes
import datetime as _dt
import threading
import time
import traceback

from PySide6 import QtCore, QtGui

from wisland.core.config import cfg
from wisland.services.netease import NeteaseLog
from wisland.services.kuwo import KuwoMonitor

try:
    from winrt.windows.media.control import (
        GlobalSystemMediaTransportControlsSessionManager as _Manager,
    )
    from winrt.windows.storage.streams import Buffer as _Buffer, InputStreamOptions as _ISO
except Exception:  # noqa: BLE001
    traceback.print_exc()
    _Manager = None

POLL_S = 0.7
VK_MEDIA_NEXT, VK_MEDIA_PREV, VK_MEDIA_PLAY_PAUSE = 0xB0, 0xB1, 0xB3
_user32 = ctypes.WinDLL("user32")


def media_key(vk: int):
    """模拟键盘媒体键：播放器没有接入系统媒体控件（SMTC）时也能控制大多数播放器。"""
    try:
        _user32.keybd_event(vk, 0, 0x1, 0)          # KEYEVENTF_EXTENDEDKEY
        _user32.keybd_event(vk, 0, 0x1 | 0x2, 0)    # | KEYEVENTF_KEYUP
    except Exception:  # noqa: BLE001
        traceback.print_exc()
_PLAYING = 4  # GlobalSystemMediaTransportControlsSessionPlaybackStatus.PLAYING

_FRIENDLY = [
    ("cloudmusic", "网易云音乐"),
    ("bilibili", "哔哩哔哩"),
    ("chrome", "Chrome"),
    ("zen", "Zen"),
    ("msedge", "Edge"),
    ("firefox", "Firefox"),
    ("spotify", "Spotify"),
    ("qqmusic", "QQ音乐"),
    ("kwmusic", "酷我音乐"),
    ("soda", "汽水音乐"),
    ("汽水", "汽水音乐"),
    ("kugou", "酷狗音乐"),
]


def friendly_name(app_id: str) -> str:
    low = (app_id or "").lower()
    for key, name in _FRIENDLY:
        if key in low:
            return name
    s = app_id or ""
    for sep in ("!", "\\", "/"):
        s = s.rsplit(sep, 1)[-1]
    if s.lower().endswith(".exe"):
        s = s[:-4]
    return s or "媒体"


def _secs(v) -> float:
    """TimeSpan -> 秒（pywinrt 映射为 datetime.timedelta；兼容 int ticks）。"""
    if v is None:
        return 0.0
    if isinstance(v, _dt.timedelta):
        return v.total_seconds()
    try:
        return float(v) / 1e7
    except Exception:  # noqa: BLE001
        return 0.0


def _download_cover(url: str):
    """下载专辑封面（小图）-> QImage | None。"""
    try:
        from wisland.core import net as _net
        u = url.replace("http://", "https://", 1)
        r = _net.get(u + ("&" if "?" in u else "?") + "param=240y240", timeout=8.0)
        r.raise_for_status()
        img = QtGui.QImage.fromData(r.content)
        return None if img.isNull() else img
    except Exception:  # noqa: BLE001
        return None


def _qq_cover(title: str, artist: str):
    """酷我音乐没有系统媒体封面接口，用 QQ 音乐公开搜索补一张专辑封面。"""
    try:
        from wisland.core import net as _net
        r = _net.get(
            "https://c.y.qq.com/soso/fcgi-bin/client_search_cp",
            params={"w": f"{title} {artist}".strip(), "p": 1, "n": 5,
                    "format": "json", "cr": 1, "new_json": 1},
            headers={"Referer": "https://y.qq.com/"}, timeout=8.0)
        r.raise_for_status()
        rows = (((r.json().get("data") or {}).get("song") or {}).get("list")) or []
        low = title.lower()
        for row in rows:
            mid = ((row.get("album") or {}).get("mid") or "").strip()
            name = (row.get("title") or "").strip().lower()
            if not mid or not name:
                continue
            if name == low or low in name or name in low:
                return _download_cover(f"https://y.qq.com/music/photo_new/T002R300x300M000{mid}.jpg")
    except Exception:  # noqa: BLE001
        pass
    return None


def _empty_state() -> dict:
    return {
        "has_session": False, "app_id": "", "app_name": "", "title": "", "artist": "",
        "album": "", "playing": False, "position": 0.0, "duration": 0.0,
        "stamp": time.monotonic(), "can_prev": False, "can_next": False, "song_id": "", "source": "",
    }


class MediaService(QtCore.QObject):
    changed = QtCore.Signal(dict)
    cover_changed = QtCore.Signal(object)   # QtGui.QImage | None

    def __init__(self, parent=None):
        super().__init__(parent)
        self.state: dict = _empty_state()
        self._loop: asyncio.AbstractEventLoop | None = None
        self._thread: threading.Thread | None = None
        self._stop = threading.Event()
        self._mgr = None
        self._session = None
        self._track_key = None
        self._cover_tries = 0
        self._cover_task = None
        self._last_emit = None
        self._netease = NeteaseLog()
        self._kuwo = KuwoMonitor()

    # ---------------- 生命周期 ----------------
    def start(self):
        if self._thread and self._thread.is_alive():
            return
        if _Manager is None:
            self.changed.emit(dict(self.state))
            return
        self._stop.clear()
        self._thread = threading.Thread(target=self._run, name="wisland-media", daemon=True)
        self._thread.start()

    def stop(self):
        self._stop.set()
        loop = self._loop
        if loop is not None:
            try:
                loop.call_soon_threadsafe(lambda: None)
            except RuntimeError:
                pass
        if self._thread:
            self._thread.join(timeout=2)
        self._thread = None

    def _run(self):
        loop = asyncio.new_event_loop()
        self._loop = loop
        asyncio.set_event_loop(loop)
        try:
            loop.run_until_complete(self._main())
        except Exception:  # noqa: BLE001
            traceback.print_exc()
        finally:
            self._loop = None
            try:
                loop.close()
            except Exception:  # noqa: BLE001
                pass

    async def _main(self):
        denied = False
        while not self._stop.is_set():
            try:
                if self._mgr is None:
                    self._mgr = await _Manager.request_async()
                    denied = False
                await self._poll()
            except PermissionError:
                if not denied:
                    denied = True
                self._mgr = None
                self._session = None
            except Exception:  # noqa: BLE001
                traceback.print_exc()
                self._mgr = None
                self._session = None
            # 分段睡眠以便快速退出
            end = time.monotonic() + (10.0 if denied else POLL_S)
            while not self._stop.is_set() and time.monotonic() < end:
                await asyncio.sleep(0.1)

    # ---------------- 轮询 ----------------
    def _choose(self, sessions):
        prio = [str(p).lower() for p in (cfg.get("media.priority") or [])]

        def rank(s):
            aid = (s.source_app_user_model_id or "").lower()
            for i, p in enumerate(prio):
                if p in aid:
                    return i
            return len(prio)

        cands = []
        for s in sessions:
            try:
                info = s.get_playback_info()
                playing = info is not None and int(info.playback_status) == _PLAYING
            except Exception:  # noqa: BLE001
                playing = False
            cands.append((0 if playing else 1, rank(s), s))
        if not cands:
            return None
        cands.sort(key=lambda t: (t[0], t[1]))
        return cands[0][2]

    async def _poll(self):
        sessions = list(self._mgr.get_sessions() or [])
        s = self._choose(sessions)
        smtc_playing = False
        if s is not None:
            try:
                info = s.get_playback_info()
                smtc_playing = info is not None and int(info.playback_status) == _PLAYING
            except Exception:  # noqa: BLE001
                pass
        aid = (s.source_app_user_model_id or "").lower() if s is not None else ""
        # 酷我音乐不接入系统媒体控件，读取它的本地播放事件 + 音频会话状态
        kw = None
        try:
            self._kuwo.poll()
            kw = self._kuwo.snapshot()
        except Exception:  # noqa: BLE001
            traceback.print_exc()
        # 网易云默认不接入系统媒体控件（即使接入也没有进度），优先用它的本地日志
        ne = None
        if cfg.get("media.netease_log", True):
            try:
                self._netease.poll()
                ne = self._netease.snapshot()
            except Exception:  # noqa: BLE001
                traceback.print_exc()
        if ne is not None and not (kw is not None and kw["playing"] and not ne["playing"]):
            if s is None or "cloudmusic" in aid or (ne["playing"] and not smtc_playing):
                self._session = s if s is not None and "cloudmusic" in aid else None
                await self._publish_netease(ne)
                return
        if kw is not None:
            if s is None or "kwmusic" in aid or (kw["playing"] and not smtc_playing):
                self._session = None
                await self._publish_kuwo(kw)
                return
        self._session = s
        if s is None:
            st = _empty_state()
            if self.state.get("has_session") or self._last_emit is None:
                self._track_key = None
                self.cover_changed.emit(None)
                self._publish(st, force=True)
            return

        app_id = s.source_app_user_model_id or ""
        try:
            props = await s.try_get_media_properties_async()
        except Exception:  # noqa: BLE001
            props = None
        title = (props.title if props else "") or ""
        artist = (props.artist if props else "") or ""
        album = (props.album_title if props else "") or ""

        info = s.get_playback_info()
        playing = bool(info and int(info.playback_status) == _PLAYING)
        can_prev = can_next = False
        if info and info.controls:
            can_prev = bool(info.controls.is_previous_enabled)
            can_next = bool(info.controls.is_next_enabled)

        pos = dur = 0.0
        try:
            tl = s.get_timeline_properties()
            if tl:
                start = _secs(tl.start_time)
                dur = max(0.0, _secs(tl.end_time) - start)
                pos = max(0.0, _secs(tl.position) - start)
                # 按 last_updated_time 外推到“现在”
                if playing:
                    lut = tl.last_updated_time
                    if isinstance(lut, _dt.datetime) and lut.year > 1601:
                        now = _dt.datetime.now(_dt.timezone.utc)
                        if lut.tzinfo is None:
                            lut = lut.replace(tzinfo=_dt.timezone.utc)
                        age = (now - lut).total_seconds()
                        if 0 < age < 6 * 3600:
                            pos += age
                if dur > 0:
                    pos = min(pos, dur)
        except Exception:  # noqa: BLE001
            pass

        st = {
            "has_session": True, "app_id": app_id, "app_name": friendly_name(app_id),
            "title": title, "artist": artist, "album": album, "playing": playing,
            "position": pos, "duration": dur, "stamp": time.monotonic(),
            "can_prev": can_prev, "can_next": can_next, "song_id": "", "source": "smtc",
        }

        key = (app_id, title, artist, album)
        if key != self._track_key:
            self._track_key = key
            self._cover_tries = 0
            self.cover_changed.emit(None)
            self._start_cover(props, key, app_id, title, artist)
        self._publish(st)

    def _start_cover(self, props, key, app_id: str, title: str, artist: str):
        """封面后台加载，绝不阻塞媒体轮询（汽水音乐的 SMTC 封面流可能一直不返回）。"""
        low = (app_id or "").lower()
        use_thumb = not ("汽水" in low or "soda" in low)
        async def worker():
            img = None
            if use_thumb and props is not None:
                try:
                    img = await asyncio.wait_for(self._read_cover(props), timeout=2.5)
                except Exception:  # noqa: BLE001
                    img = None
            if img is None and (title or artist):
                try:
                    img = await asyncio.get_running_loop().run_in_executor(
                        None, _qq_cover, title, artist)
                except Exception:  # noqa: BLE001
                    img = None
            if self._track_key == key and img is not None:
                self.cover_changed.emit(img)
            try:
                if self._cover_task is asyncio.current_task():
                    self._cover_task = None
            except Exception:  # noqa: BLE001
                pass
        try:
            old = self._cover_task
            if old is not None and not old.done():
                old.cancel()
            self._cover_task = asyncio.create_task(worker())
        except Exception:  # noqa: BLE001
            pass

    async def _publish_netease(self, ne: dict):
        st = {
            "has_session": True, "app_id": "cloudmusic.exe", "app_name": "网易云音乐",
            "title": ne["title"], "artist": ne["artist"], "album": ne["album"], "playing": ne["playing"],
            "position": ne["position"], "duration": ne["duration"], "stamp": ne["stamp"],
            "can_prev": True, "can_next": True, "song_id": ne["song_id"], "source": "netease",
        }
        key = ("netease", ne["song_id"])
        if key != self._track_key:
            self._track_key = key
            img = None
            if ne.get("cover"):
                img = await asyncio.get_running_loop().run_in_executor(None, _download_cover, ne["cover"])
            self.cover_changed.emit(img)
        self._publish(st)

    async def _publish_kuwo(self, kw: dict):
        st = {
            "has_session": True, "app_id": "kwmusic.exe", "app_name": "酷我音乐",
            "title": kw["title"], "artist": kw["artist"], "album": kw["album"],
            "playing": kw["playing"], "position": kw["position"], "duration": 0.0,
            "stamp": kw["stamp"], "can_prev": True, "can_next": True,
            "song_id": "", "source": "kuwo",
        }
        key = ("kuwo", kw["rid"], kw["title"], kw["artist"])
        if key != self._track_key:
            self._track_key = key
            self.cover_changed.emit(None)
            try:
                asyncio.create_task(self._load_kuwo_cover(kw["title"], kw["artist"], key))
            except Exception:  # noqa: BLE001
                pass
        self._publish(st)

    async def _load_kuwo_cover(self, title: str, artist: str, key):
        try:
            img = await asyncio.get_running_loop().run_in_executor(None, _qq_cover, title, artist)
            if self._track_key == key:
                self.cover_changed.emit(img)
        except Exception:  # noqa: BLE001
            pass

    def _publish(self, st: dict, force: bool = False):
        cmp = {k: v for k, v in st.items() if k not in ("stamp", "position")}
        prev = self.state
        drift = False
        if prev.get("has_session") and st.get("has_session"):
            # 位置与外推值差太多（拖动进度、暂停时）才视为变化
            expect = prev.get("position", 0.0)
            if prev.get("playing"):
                expect += st["stamp"] - prev.get("stamp", st["stamp"])
            drift = abs(expect - st["position"]) > 1.5
        self.state = st
        if force or drift or cmp != self._last_emit:
            self._last_emit = cmp
            self.changed.emit(dict(st))

    async def _read_cover(self, props):
        try:
            thumb = props.thumbnail if props else None
            if thumb is None:
                return None
            stream = await thumb.open_read_async()
            size = int(stream.size)
            if size <= 0 or size > 20 * 1024 * 1024:
                return None
            buf = _Buffer(size)
            out = await stream.read_async(buf, size, _ISO.READ_AHEAD)
            data = bytes(memoryview(out))[: int(out.length)]
            try:
                stream.close()
            except Exception:  # noqa: BLE001
                pass
            img = QtGui.QImage.fromData(data)
            return None if img.isNull() else img
        except Exception:  # noqa: BLE001
            traceback.print_exc()
            return None

    # ---------------- 控制 ----------------
    def _submit(self, make_coro, fallback_vk: int | None = None):
        """在媒体线程里对当前会话执行操作；没有会话 / 会话拒绝时改发键盘媒体键。"""
        loop = self._loop
        if loop is None or self._session is None:
            if fallback_vk is not None:
                media_key(fallback_vk)
            return

        async def wrapper():
            ok = False
            try:
                s = self._session
                if s is not None:
                    ok = bool(await make_coro(s))
                    await asyncio.sleep(0.15)
                    await self._poll()
            except Exception:  # noqa: BLE001
                traceback.print_exc()
            if not ok and fallback_vk is not None:
                media_key(fallback_vk)

        try:
            asyncio.run_coroutine_threadsafe(wrapper(), loop)
        except RuntimeError:
            if fallback_vk is not None:
                media_key(fallback_vk)

    def play_pause(self):
        self._submit(lambda s: s.try_toggle_play_pause_async(), VK_MEDIA_PLAY_PAUSE)

    def next(self):
        self._submit(lambda s: s.try_skip_next_async(), VK_MEDIA_NEXT)

    def prev(self):
        self._submit(lambda s: s.try_skip_previous_async(), VK_MEDIA_PREV)

    def seek(self, seconds: float):
        def go(s):
            start = 0.0
            try:
                start = _secs(s.get_timeline_properties().start_time)
            except Exception:  # noqa: BLE001
                pass
            return s.try_change_playback_position_async(int((max(0.0, seconds) + start) * 1e7))
        self._submit(go)
