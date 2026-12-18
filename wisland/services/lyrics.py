# -*- coding: utf-8 -*-
"""歌词：优先按平台/歌曲信息多源匹配（网易云、QQ 音乐、LRCLIB）。

- 网易云音乐：读取本地日志得到歌曲 id，直接按 id 取歌词
- 其它播放器（QQ 音乐、浏览器、Spotify 等）：清理平台后缀/标题格式后，依次尝试
  QQ 音乐（中文曲库全）、网易云搜索、LRCLIB，按「歌名 + 歌手 + 时长」评分选最匹配的一首
- 平台没有给出时长（如部分 SMTC/浏览器会话）时不再直接放弃，仍按歌名/歌手匹配

信号 ready(key)：某首歌的歌词取到了（或确认没有），界面收到后重新查询 line()。
"""
from __future__ import annotations

import bisect
import html
import re
import threading
import time
import unicodedata

from PySide6 import QtCore

from wisland.core.bg import run_bg, ui
from wisland.core.config import cfg

API = "https://music.163.com/api"
HEADERS = {"Referer": "https://music.163.com/", "User-Agent": "Mozilla/5.0 (Windows NT 10.0; Win64; x64)"}
QQ_SEARCH = "https://c.y.qq.com/soso/fcgi-bin/client_search_cp"
QQ_LYRIC = "https://c.y.qq.com/lyric/fcgi-bin/fcg_query_lyric_new.fcg"
QQ_HEADERS = {"Referer": "https://y.qq.com/", "User-Agent": "Mozilla/5.0 (Windows NT 10.0; Win64; x64)"}
LRCLIB_HEADERS = {"User-Agent": "Wisland (https://github.com/AsamiAkito/wisland)",
                  "Referer": "https://lrclib.net/"}
_TS = re.compile(r"\[(\d{1,3}):(\d{1,2})(?:[.:](\d{1,3}))?\]")
# 开头的制作信息（作词 / 作曲 / 编曲 …）不当作歌词显示
_CREDIT = re.compile(r"^\s*[^\s:：][^:：\n]{0,59}\s*[:：]")
# 标题/歌手里的站点后缀，例如「晴天 - 周杰伦 - QQ音乐」
_SITE_TAIL = re.compile(
    r"(?:\s*[-–—|·:：]\s*|\s+)(?:qq\s*音乐|qqmusic|网易云音乐|网易云|酷狗音乐|酷狗|酷我音乐|酷我|"
    r"汽水音乐|咪咕音乐|华为音乐|抖音音乐|抖音|哔哩哔哩|bilibili|youtube(?:\s*music)?|"
    r"spotify|apple\s*music|music)\s*$", re.I)
_BRACKETS = re.compile(r"[\(（\[【<《][^\)）\]】>》]*[\)）\]】>》]")
_SPLIT_ARTIST = re.compile(r"\s*(?:/|、|&|,|，|;|；|\bfeat\.?\b|\bft\.?\b|\bx\b|×)\s*", re.I)
_SEP_TITLE = re.compile(r"\s+[-–—|]\s+")
_PUNCT = re.compile(r"[\s\-–—·.,，。!！?？'\"“”‘’~～_/\\|:：]+")
# 网络失败（超时、代理不可用）不当成“这首歌没有歌词”：先冷却，再重试几次
RETRY_DELAY = 15.0
MAX_TRIES = 3


def _norm(value: str) -> str:
    return " ".join(unicodedata.normalize("NFKC", value or "").casefold().split())


def _clean(value: str) -> str:
    s = unicodedata.normalize("NFKC", value or "").strip().strip("\"'“”‘’")
    s = re.sub(r"\s+", " ", s)
    # 平台可能给出「歌名 - 歌手 - QQ音乐」这类标题，反复去掉末尾站点名
    for _ in range(3):
        t = _SITE_TAIL.sub("", s).strip(" -–—|·:：")
        if t == s:
            break
        s = t
    return s


def _name(value: str) -> str:
    return _norm(_clean(value))


def _plain_name(value: str) -> str:
    """用于模糊匹配：去括号版本、去标点空格、忽略大小写。"""
    s = _BRACKETS.sub(" ", _clean(value))
    s = _norm(s)
    return _PUNCT.sub("", s)


def _artist_tokens(value: str) -> list[str]:
    out: list[str] = []
    raw = _clean(value)
    if not raw:
        return out
    candidates = [raw] + _BRACKETS.findall(raw)
    for chunk in candidates:
        inner = _BRACKETS.sub(" ", chunk)
        for part in _SPLIT_ARTIST.split(inner):
            p = _plain_name(part)
            if p and p not in out:
                out.append(p)
    # 保留括号内别名（例如「冯沁苑(买辣椒也用券)」）
    for inner in _BRACKETS.findall(raw):
        p = _plain_name(inner.strip("()（）[]【】<>《》"))
        if p and p not in out:
            out.append(p)
    return out


def _variants(m: dict) -> list[tuple[str, str]]:
    """从播放器元数据生成若干 (歌名, 歌手) 查询写法，优先使用原始写法。"""
    title = _clean(m.get("title") or "")
    artist = _clean(m.get("artist") or "")
    out: list[tuple[str, str]] = []
    seen: set[tuple[str, str]] = set()

    def add(t: str, a: str):
        t, a = _clean(t), _clean(a)
        if not t:
            return
        k = (_norm(t), _norm(a))
        if k not in seen:
            seen.add(k)
            out.append((t, a))

    add(title, artist)
    # 常见于浏览器 / 部分播放器：「歌名 - 歌手」全写在 title 里
    parts = _SEP_TITLE.split(title, maxsplit=1)
    if len(parts) == 2:
        left, right = parts[0].strip(), parts[1].strip()
        add(left, artist or right)
        if artist:
            add(left, artist)
        if right and not artist:
            add(left, "")
            add(right, left)
    base_title = _BRACKETS.sub(" ", title).strip()
    if base_title and _norm(base_title) != _norm(title):
        add(base_title, artist)
        bp = _SEP_TITLE.split(base_title, maxsplit=1)
        if len(bp) == 2:
            add(bp[0].strip(), artist or bp[1].strip())
    base_artist = _BRACKETS.sub(" ", artist).strip()
    if base_artist and _norm(base_artist) != _norm(artist):
        add(title, base_artist)
    return out[:6]


def _title_rank(want: str, got: str) -> int:
    if not want or not got:
        return 9
    if _name(want) == _name(got):
        return 0
    a, b = _plain_name(want), _plain_name(got)
    if not a or not b:
        return 9
    if a == b:
        return 1
    if len(a) >= 2 and len(b) >= 2 and (a in b or b in a):
        return 2
    return 9


def _artist_rank(want: str, got: str) -> int:
    if not _clean(want):
        return 1
    wa = _artist_tokens(want)
    ga = _artist_tokens(got)
    if not wa or not ga:
        return 1
    for x in wa:
        for y in ga:
            if x == y or (len(x) >= 2 and len(y) >= 2 and (x in y or y in x)):
                return 0
    return 1


def _score(want_title: str, want_artist: str, got_title: str, got_artist: str,
           want_dur: float, got_dur: float):
    """返回越小越好的匹配分；明显不匹配时返回 None。"""
    tr = _title_rank(want_title, got_title)
    if tr > 2:
        return None
    ar = _artist_rank(want_artist, got_artist)
    dur_known = 30 <= want_dur <= 15 * 60 and got_dur > 0
    delta = abs(want_dur - got_dur) if dur_known else 30.0
    if not dur_known:
        dr = 1
    elif delta <= 3:
        dr = 0
    elif delta <= 10:
        dr = 1
    elif delta <= 25:
        dr = 2
    else:
        dr = 3
    # 有歌手信息时优先要求歌手匹配；只有歌名完全一致且时长接近才允许歌手不同（如别名）
    if _clean(want_artist) and ar != 0 and not (tr == 0 and (not dur_known or delta <= 8)):
        return None
    if not _clean(want_artist) and tr == 2 and not (dur_known and delta <= 8):
        return None
    return (tr, ar, dr, round(delta, 1))


def _is_header_line(body: str, title: str, artist: str) -> bool:
    if _CREDIT.match(body):
        return True
    nb = _plain_name(body)
    nt = _plain_name(title)
    na = _plain_name(artist)
    if not nb:
        return True
    if nt and nt in nb and re.search(r"[-–—|]", body):
        return True
    if nt and na and nt in nb and na in nb:
        return True
    if re.match(r"^(作词|作曲|编曲|制作|混音|母带|词|曲|编|制作人|OP|SP|出品|监制|统筹|企划|"
                r"和声|录音|吉他|贝斯|鼓|键盘|弦乐|演唱|原唱|词曲)\s*[:：]", body):
        return True
    if re.match(r"^(?:lyrics?|words?|composed?|arranged?|produced?|written?|mixed?|mastered?|"
                r"recorded?|engineered?|vocals?|backing\s+vocals?|guitars?|bass|drums?|keyboards?)\s+by\b",
                body, re.I):
        return True
    return False


def parse_lrc(text: str, title: str = "", artist: str = "") -> list[tuple[float, str]]:
    out = []
    for raw in (text or "").splitlines():
        stamps = list(_TS.finditer(raw))
        if not stamps:
            continue
        body = raw[stamps[-1].end():].strip()
        for m in stamps:
            frac = m.group(3) or "0"
            t = int(m.group(1)) * 60 + int(m.group(2)) + int(frac) / (10 ** len(frac))
            out.append((t, body))
    out.sort(key=lambda x: x[0])
    # 去掉开头连续的制作信息行 / 歌名-歌手标题行
    i = 0
    while i < len(out) and (not out[i][1] or (out[i][0] < 40 and _is_header_line(out[i][1], title, artist))):
        i += 1
    return out[i:]


class Lyrics:
    def __init__(self, lines: list[tuple[float, str]], trans: list[tuple[float, str]]):
        self.times = [t for t, _ in lines]
        self.lines = [s for _, s in lines]
        tmap = {round(t, 1): s for t, s in trans if s}
        self.trans = [tmap.get(round(t, 1), "") for t in self.times]

    def __bool__(self):
        return bool(self.lines)

    def at(self, pos: float) -> tuple[int, str, str]:
        """-> (行号, 歌词, 翻译)；还没到第一行时行号为 -1。"""
        i = bisect.bisect_right(self.times, pos + 0.15) - 1
        if i < 0:
            return -1, "", ""
        return i, self.lines[i], self.trans[i]


class _LazyClient:
    """延迟创建 httpx.Client，避免启动时立即导入 httpx；兼容测试直接调用 close() 或替换 _client。"""

    def __init__(self):
        self._real = None

    def _ensure(self):
        if self._real is None:
            import httpx
            self._real = httpx.Client(timeout=httpx.Timeout(8.0, connect=4.0), headers=HEADERS)
        return self._real

    def get(self, *args, **kwargs):
        return self._ensure().get(*args, **kwargs)

    def close(self):
        if self._real is not None:
            self._real.close()
            self._real = None


class LyricsService(QtCore.QObject):
    ready = QtCore.Signal(str)

    def __init__(self, parent=None):
        super().__init__(parent)
        ui(lambda: None)
        self._client = _LazyClient()
        self._cache: dict[str, Lyrics | None] = {}
        self._pending: set[str] = set()
        self._tries: dict[str, int] = {}        # 网络失败次数
        self._retry_at: dict[str, float] = {}   # 下一次允许重试的时间
        self._lock = threading.Lock()

    @staticmethod
    def key(m: dict) -> str:
        if m.get("song_id"):
            return "id:" + str(m["song_id"])
        return "q:" + repr((m.get("title"), m.get("artist"), m.get("album"), round(m.get("duration") or 0)))

    def get(self, m: dict) -> Lyrics | None:
        """返回已缓存的歌词；没有时在后台获取，取到后发 ready(key)。"""
        if not cfg.get("media.lyrics", True) or not m.get("title"):
            return None
        k = self.key(m)
        with self._lock:
            if k in self._cache:
                return self._cache[k]
            if k in self._pending:
                return None
            if self._tries.get(k, 0) >= MAX_TRIES or time.monotonic() < self._retry_at.get(k, 0.0):
                return None
            self._pending.add(k)
        run_bg(self._fetch, dict(m), on_done=lambda res, k=k: self._done(k, res),
               on_error=lambda e, k=k: self._failed(k))
        return None

    def _done(self, k: str, res):
        with self._lock:
            self._pending.discard(k)
            self._tries.pop(k, None)
            self._retry_at.pop(k, None)
            self._cache[k] = res
            if len(self._cache) > 200:
                self._cache.pop(next(iter(self._cache)))
        self.ready.emit(k)

    def _failed(self, k: str):
        """网络失败：按次数冷却后重试，重试用尽才把这首歌记为没有歌词。"""
        with self._lock:
            self._pending.discard(k)
            tries = self._tries.get(k, 0) + 1
            self._tries[k] = tries
            if tries >= MAX_TRIES:
                self._retry_at.pop(k, None)
                self._cache[k] = None
                if len(self._cache) > 200:
                    self._cache.pop(next(iter(self._cache)))
            else:
                self._retry_at[k] = time.monotonic() + RETRY_DELAY * tries

    # ---------------- 网络 ----------------
    def _fetch(self, m: dict) -> Lyrics | None:
        import httpx
        sources = []
        if m.get("song_id"):
            sources.append(self._netease_by_id_song)
        sources += [self._qq, self._netease_search_lyrics, self._lrclib]
        last_err = None
        for source in sources:
            try:
                lyr = source(m)
            except (httpx.HTTPError, ValueError, KeyError, TypeError) as e:  # noqa: PERF203
                last_err = e
                continue
            if lyr:
                return lyr
        if last_err is not None:
            raise last_err
        return None

    def _netease_by_id(self, sid: str, m: dict) -> Lyrics | None:
        r = self._client.get(API + "/song/lyric", params={"id": sid, "lv": 1, "tv": -1})
        r.raise_for_status()
        j = r.json() or {}
        if j.get("nolyric") or j.get("uncollected"):
            return None
        lines = parse_lrc((j.get("lrc") or {}).get("lyric", ""), m.get("title", ""), m.get("artist", ""))
        trans = parse_lrc((j.get("tlyric") or {}).get("lyric", ""))
        lyr = Lyrics(lines, trans)
        return lyr if lyr else None

    def _netease_by_id_song(self, m: dict) -> Lyrics | None:
        sid = str(m.get("song_id") or "")
        return self._netease_by_id(sid, m) if sid else None

    def _netease(self, m: dict) -> Lyrics | None:
        sid = str(m.get("song_id") or "") or self._search(m)
        return self._netease_by_id(sid, m) if sid else None

    def _netease_search_lyrics(self, m: dict) -> Lyrics | None:
        sid = self._search(m)
        return self._netease_by_id(sid, m) if sid else None

    def _search(self, m: dict) -> str:
        dur = float(m.get("duration") or 0)
        best = None
        for title, artist in _variants(m)[:4]:
            q = f"{title} {artist}".strip()
            if not q:
                continue
            r = self._client.get(API + "/search/get/web", params={"s": q, "type": 1, "limit": 15})
            r.raise_for_status()
            songs = (((r.json() or {}).get("result") or {}).get("songs")) or []
            for idx, song in enumerate(songs):
                sid = song.get("id")
                if not sid:
                    continue
                cand_title = song.get("name") or ""
                arts = song.get("artists") or song.get("ar") or []
                cand_artist = " / ".join(str(a.get("name") or "") for a in arts if isinstance(a, dict))
                cand_dur = float(song.get("duration") or song.get("dt") or 0) / 1000.0
                score = _score(title, artist, cand_title, cand_artist, dur, cand_dur)
                if score is not None:
                    item = (score, idx, str(sid))
                    if best is None or item < best:
                        best = item
            if best is not None:
                break
        return best[2] if best else ""

    # ---------------- QQ 音乐 ----------------
    def _qq(self, m: dict) -> Lyrics | None:
        dur = float(m.get("duration") or 0)
        cands: dict[str, tuple] = {}
        for order, (title, artist) in enumerate(_variants(m)[:4]):
            q = f"{title} {artist}".strip()
            if not q:
                continue
            r = self._client.get(QQ_SEARCH, params={
                "w": q, "format": "json", "p": 1, "n": 12, "cr": 1, "new_json": 1, "aggr": 0,
            }, headers=QQ_HEADERS)
            r.raise_for_status()
            songs = ((((r.json() or {}).get("data") or {}).get("song") or {}).get("list")) or []
            for idx, song in enumerate(songs):
                mid = song.get("mid") or song.get("songmid")
                if not mid:
                    continue
                cand_title = song.get("name") or song.get("title") or ""
                singers = song.get("singer") or []
                cand_artist = " / ".join(str(a.get("name") or "") for a in singers if isinstance(a, dict))
                cand_dur = float(song.get("interval") or song.get("duration") or 0)
                score = _score(title, artist, cand_title, cand_artist, dur, cand_dur)
                if score is None:
                    continue
                key = str(mid)
                item = (score, order, idx, key, cand_title, cand_artist)
                if key not in cands or item[:3] < cands[key][:3]:
                    cands[key] = item
            # 已找到歌名+歌手都完全匹配且时长接近的结果，无需再试其它写法
            if cands and min(v[0] for v in cands.values()) <= (0, 0, 1, 999.0):
                break
        if not cands:
            return None
        ranked = sorted(cands.values(), key=lambda x: x[:3])
        for _, _, _, mid, cand_title, cand_artist in ranked[:5]:
            r = self._client.get(QQ_LYRIC, params={"songmid": mid, "format": "json", "nobase64": 1},
                                 headers=QQ_HEADERS)
            r.raise_for_status()
            j = r.json() or {}
            if j.get("retcode") not in (0, None) or not j.get("lyric"):
                continue
            lrc = html.unescape(str(j.get("lyric") or ""))
            trans_text = html.unescape(str(j.get("trans") or ""))
            lines = parse_lrc(lrc, cand_title, cand_artist)
            if not lines:
                continue
            trans = parse_lrc(trans_text, cand_title, cand_artist)
            return Lyrics(lines, trans)
        return None

    # ---------------- LRCLIB ----------------
    def _lrclib(self, m: dict) -> Lyrics | None:
        dur = float(m.get("duration") or 0)
        best = None
        for title, artist in _variants(m)[:4]:
            if not title:
                continue
            params_list = []
            if artist:
                params_list.append({"track_name": title, "artist_name": artist})
                params_list.append({"q": f"{title} {artist}"})
            else:
                params_list.append({"q": title})
            for params in params_list:
                response = self._client.get("https://lrclib.net/api/search", params=params,
                                            headers=LRCLIB_HEADERS)
                if response.status_code == 404:
                    continue
                response.raise_for_status()
                data = response.json()
                if isinstance(data, dict):
                    data = [data]
                if not isinstance(data, list):
                    continue
                for idx, record in enumerate(data):
                    if not isinstance(record, dict):
                        continue
                    cand_title = record.get("trackName") or ""
                    cand_artist = record.get("artistName") or ""
                    cand_dur = float(record.get("duration") or 0)
                    score = _score(title, artist, cand_title, cand_artist, dur, cand_dur)
                    if score is None:
                        continue
                    synced = record.get("syncedLyrics")
                    if not synced:
                        continue
                    lines = parse_lrc(synced, cand_title, cand_artist)
                    if not lines:
                        continue
                    item = (score, idx, lines)
                    if best is None or item[:2] < best[:2]:
                        best = item
                if best is not None:
                    return Lyrics(best[2], [])
            if best is not None:
                return Lyrics(best[2], [])
        return None