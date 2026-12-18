# -*- coding: utf-8 -*-
"""酷我音乐播放状态：读取本地 act.log 的歌曲事件 + 主窗口标题 + 音频会话状态。

酷我音乐 PC 版没有接入 Windows SMTC（系统媒体控件），所以在系统媒体会话里看不到它。
这里的做法：
  - `ACT:LYRIC` / `ACT:PLAY_MUSIC`：提供歌名、歌手、专辑、资源 id 和切歌时刻（精确锚点）
  - 酷我主窗口标题「歌名-歌手-酷我音乐」：当前实际选中的歌曲（避免 VIP 拦截歌曲的
    PLAY_MUSIC 日志抢先/滞后）；与日志歌曲互相校验
  - KwService.exe / kwmusic.exe 的音频会话是否 Active：判断播放还是暂停
  - 进度以切歌时刻为锚点按系统时钟推进；暂停时冻结，恢复时继续
不读取任何音频内容，也不修改酷我音乐。
"""
from __future__ import annotations

import collections
import ctypes
import ctypes.wintypes as wt
import glob
import os
import re
import threading
import time
from datetime import datetime

import psutil

STALE_S = 45 * 60
PRELOAD_BYTES = 512 * 1024
_log_re = re.compile(r"\[act\]\[(\d{2}-\d{2} \d{2}:\d{2}:\d{2}\.\d{3})\]\[KNF\]")


def _find_log() -> str | None:
    pats = []
    for root in (os.environ.get("ProgramFiles(x86)"), os.environ.get("ProgramFiles"),
                 os.environ.get("LOCALAPPDATA"), os.environ.get("APPDATA")):
        if not root:
            continue
        pats += [
            os.path.join(root, "kuwo", "kuwomusic", "*", "bin", "Log", "act.log"),
            os.path.join(root, "Kuwo", "kuwomusic", "*", "bin", "Log", "act.log"),
            os.path.join(root, "kuwo", "*", "bin", "Log", "act.log"),
        ]
    cands = []
    for pat in pats:
        try:
            cands += glob.glob(pat)
        except OSError:
            pass
    if not cands:
        return None
    try:
        return max(cands, key=lambda p: os.path.getmtime(p))
    except OSError:
        return cands[0]


def _norm(s: str) -> str:
    return re.sub(r"[\s\-–—_·•·、,，.。!！?？'\"“”‘’()（）\[\]【】]", "", (s or "").lower())


def _same_song(title_a: str, artist_a: str, title_b: str, artist_b: str) -> bool:
    a, b = _norm(title_a), _norm(title_b)
    if not a or not b:
        return False
    if not (a == b or a in b or b in a):
        return False
    aa, ab = _norm(artist_a), _norm(artist_b)
    if aa and ab and not (aa == ab or aa in ab or ab in aa):
        # 歌名相同但歌手不同：仍视为同一首（避免翻唱/标题差异导致切歌），但尽量谨慎
        return False
    return True


def _parse_event(line: str) -> dict | None:
    is_lyric = "|ACT:LYRIC|" in line
    is_play = "|ACT:PLAY_MUSIC|" in line
    if not (is_lyric or is_play):
        return None
    m = _log_re.search(line)
    if not m:
        return None
    fields: dict[str, str] = {}
    for part in line.split("|"):
        if ":" in part:
            k, v = part.split(":", 1)
            k = k.strip()
            if k and k not in fields:
                fields[k] = v.strip()
    title = fields.get("NA" if is_play else "N", "").strip()
    if not title:
        return None
    ts = 0.0
    try:
        dt = datetime.strptime(f"{datetime.now().year}-{m.group(1)}", "%Y-%m-%d %H:%M:%S.%f")
        ts = dt.timestamp()
    except ValueError:
        pass
    return {
        "kind": "lyric" if is_lyric else "play",
        "title": title,
        "artist": fields.get("AR" if is_play else "A", "").strip(),
        "album": fields.get("AL", "").strip() if is_play else "",
        "rid": fields.get("RID", "").strip() if is_play else "",
        "ts": ts,
    }


def _window_song(kw_pids: set[int]) -> tuple[str, str]:
    """读取酷我主窗口标题（如「风中的承诺-李翊君-酷我音乐」）-> (歌名, 歌手)。"""
    if not kw_pids:
        return "", ""
    user32 = ctypes.windll.user32
    found: list[str] = []
    EnumProc = ctypes.WINFUNCTYPE(wt.BOOL, wt.HWND, wt.LPARAM)

    def cb(hwnd, _):
        try:
            if not user32.IsWindowVisible(hwnd):
                return True
            pid = wt.DWORD()
            user32.GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
            if pid.value not in kw_pids:
                return True
            n = user32.GetWindowTextLengthW(hwnd)
            if n <= 0:
                return True
            buf = ctypes.create_unicode_buffer(n + 1)
            user32.GetWindowTextW(hwnd, buf, n + 1)
            t = buf.value.strip()
            if t.endswith("酷我音乐"):
                t = t[:-4].strip(" -–—")
                if t:
                    found.append(t)
                    return False
        except Exception:  # noqa: BLE001
            pass
        return True

    try:
        user32.EnumWindows(EnumProc(cb), 0)
    except Exception:  # noqa: BLE001
        pass
    if not found:
        return "", ""
    t = found[0]
    left, sep, right = t.rpartition("-")
    if sep and left.strip():
        return left.strip(), right.strip()
    return t, ""


class KuwoMonitor:
    """在媒体线程中定期调用 poll()；snapshot() 返回当前播放状态（没有酷我音乐时为 None）。"""

    def __init__(self, path: str | None = None):
        self.path = path
        self._offset = -1
        self._carry = b""
        self._lock = threading.Lock()
        self._com_init = False
        self._pids_at = 0.0
        self._kw_pids: set[int] = set()
        self._audio_pids: set[int] = set()
        self._events: collections.deque = collections.deque(maxlen=30)
        self._new_events: list[dict] = []
        self._preload = True
        self._new_track = False
        self.track: dict | None = None
        self.playing = False
        self.anchor = 0.0
        self.paused_pos = 0.0
        self.paused_valid = False
        self._applied_ev = None

    def _processes(self) -> tuple[set[int], set[int]]:
        now = time.monotonic()
        if now - self._pids_at < 1.5:
            return self._kw_pids, self._audio_pids
        kw, audio = set(), set()
        for p in psutil.process_iter(["pid", "name"]):
            try:
                name = (p.info.get("name") or "").lower()
                pid = int(p.info.get("pid") or 0)
            except Exception:  # noqa: BLE001
                continue
            if pid <= 0:
                continue
            if name == "kwmusic.exe":
                kw.add(pid)
                audio.add(pid)
            elif name == "kwservice.exe":
                audio.add(pid)
        self._pids_at = now
        self._kw_pids, self._audio_pids = kw, audio
        return kw, audio

    def _audio_active(self, audio_pids: set[int]) -> bool:
        if not audio_pids:
            return False
        try:
            if not self._com_init:
                try:
                    ctypes.windll.ole32.CoInitializeEx(None, 2)
                except Exception:  # noqa: BLE001
                    pass
                self._com_init = True
            from pycaw.pycaw import AudioUtilities
            for sess in AudioUtilities.GetAllSessions():
                try:
                    if int(sess.ProcessId) in audio_pids and int(sess.State) == 1:
                        return True
                except Exception:  # noqa: BLE001
                    continue
        except Exception:  # noqa: BLE001
            pass
        return False

    def _read_log(self):
        if not self.path or not os.path.exists(self.path):
            self.path = _find_log()
            if not self.path:
                return
        try:
            size = os.path.getsize(self.path)
        except OSError:
            return
        with self._lock:
            if self._offset < 0 or size < self._offset:   # 首次读取 / 日志被重建
                start = max(0, size - PRELOAD_BYTES)
                try:
                    with open(self.path, "rb") as f:
                        f.seek(start)
                        data = f.read(size - start)
                except OSError:
                    return
                self._offset = size
                self._carry = b""
                if start > 0:
                    cut = data.find(b"\n")
                    data = data[cut + 1:] if cut >= 0 else b""
                self._events.clear()
                for raw in data.split(b"\n"):
                    ev = _parse_event(raw.decode("gb18030", "replace"))
                    if ev:
                        self._events.append(ev)
                self._new_events = list(self._events)
                self._preload = True
                return
            if size <= self._offset:
                return
            try:
                with open(self.path, "rb") as f:
                    f.seek(self._offset)
                    data = f.read(size - self._offset)
            except OSError:
                return
            self._offset = size
            buf = self._carry + data
            cut = buf.rfind(b"\n")
            if cut < 0:
                self._carry = buf[-65536:]
                return
            self._carry = buf[cut + 1:][-65536:]
            for raw in buf[:cut + 1].split(b"\n"):
                ev = _parse_event(raw.decode("gb18030", "replace"))
                if ev:
                    self._events.append(ev)
                    self._new_events.append(ev)

    def _set_track(self, ev: dict, use_event_time: bool = True):
        age = 0.0
        if use_event_time and ev.get("ts"):
            age = max(0.0, min(STALE_S, time.time() - ev["ts"]))
        self.track = {
            "title": ev["title"], "artist": ev.get("artist", ""),
            "album": ev.get("album", ""), "rid": ev.get("rid", "") or f"{ev['title']}—{ev.get('artist', '')}",
        }
        self.anchor = time.monotonic() - age
        self.paused_pos = 0.0
        self.paused_valid = False
        self.playing = False
        self._applied_ev = ev
        self._new_track = True

    def _match_event(self, title: str, artist: str) -> dict | None:
        for ev in reversed(self._events):
            if _same_song(title, artist, ev["title"], ev.get("artist", "")):
                return ev
        return None

    def poll(self):
        kw_pids, audio_pids = self._processes()
        if not kw_pids and not audio_pids:
            self.track = None
            self.playing = False
            self._offset = -1
            self._events.clear()
            self._new_events = []
            self._applied_ev = None
            return
        self._read_log()
        wt_title, wt_artist = _window_song(kw_pids)
        events, self._new_events = self._new_events, []
        self._new_track = False

        if wt_title:
            # 窗口标题是当前实际歌曲；用匹配的日志事件补全元数据与切歌时刻
            matched = self._match_event(wt_title, wt_artist)
            if self.track is None or not _same_song(wt_title, wt_artist, self.track["title"], self.track.get("artist", "")):
                if matched is not None:
                    self._set_track(matched, use_event_time=True)
                    if wt_artist and not self.track["artist"]:
                        self.track["artist"] = wt_artist
                else:
                    self._set_track({"title": wt_title, "artist": wt_artist}, use_event_time=False)
            elif matched is not None and matched is not self._applied_ev:
                # 同一首歌重新起播（日志出现新的匹配事件）-> 重新对齐锚点
                self._set_track(matched, use_event_time=True)
        else:
            # 窗口不可见时退回日志：优先最新 LYRIC 事件，其次 PLAY_MUSIC
            lyric = next((e for e in reversed(events) if e["kind"] == "lyric"), None)
            latest = lyric or (events[-1] if events else None)
            if latest is not None and latest is not self._applied_ev:
                self._set_track(latest, use_event_time=True)

        active = self._audio_active(audio_pids)
        now = time.monotonic()
        if self.track is not None:
            if active:
                if not self.playing:
                    if self.paused_valid:
                        self.anchor = now - self.paused_pos
                    self.playing = True
            elif self.playing:
                self.paused_pos = max(0.0, now - self.anchor)
                self.paused_valid = True
                self.playing = False
            elif self._new_track and not self.paused_valid:
                # 启动时读到的是很久以前的歌曲事件、但当前并未播放：
                # 事件时刻只代表当时起播，中间可能暂停过，不能直接当时钟锚点；
                # 先记为“已暂停在估算位置”，之后真正恢复时从该位置继续。
                self.paused_pos = 0.0
                self.paused_valid = True

    def snapshot(self) -> dict | None:
        kw_pids, _ = self._processes()
        if not kw_pids:
            return None
        with self._lock:
            if self.track is None:
                return None
            now = time.monotonic()
            pos = (now - self.anchor) if self.playing else self.paused_pos
            if pos < 0 or pos > STALE_S:
                return None
            return {
                "title": self.track["title"], "artist": self.track.get("artist", ""),
                "album": self.track.get("album", ""), "rid": self.track.get("rid", ""),
                "playing": self.playing, "position": max(0.0, pos), "duration": 0.0,
                "stamp": now,
            }