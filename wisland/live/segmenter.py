# -*- coding: utf-8 -*-
"""实时字幕「句子级」智能断句状态机（ASR → Segmenter → 翻译调度 之间的独立模块）。

职责
----
- 汇总 ASR 最终识别文本（VAD 每段一次 Final ASR 的输出）与 VAD 停顿时长、流式修订；
- 用 强/弱标点 + 接续词 + 日语谓语/句末语气 + 停顿分级 + 最大长度/等待时间 联合判断句界；
- 只把「稳定完整句」作为 Final 交给翻译调度（Partial / Stable / Final 三态中的后两态，
  其中 Partial 由 Pipeline 的滚动草稿承担，本模块只产出 Stable(pending) 与 Final(sentence)）；
- 不丢字、不重复、不无限积累；停止/新会话可 reset 丢弃未提交文本与旧任务隔离。

纯 Python、线程安全（RLock）、所有时间参数可注入，便于离线自动化测试（不依赖 Qt/音频设备）。
"""
from __future__ import annotations

import re
import threading
import time
import uuid
from collections import deque
from dataclasses import dataclass, field
from typing import Any

from .sentence import (
    detect_lang,
    ends_with_strong,
    semantic_split,
    sentence_complete,
    split_complete_prefix,
    split_prefix_semantic,
)

_WS_RE = re.compile(r"[ \t\u3000]+")


def normalize_asr_text(text: Any) -> str:
    """只规整空白，不改写/不伪造 ASR 文本与标点。"""
    s = str(text or "").replace("\r", " ").replace("\n", " ")
    return _WS_RE.sub(" ", s).strip()


@dataclass
class SegmenterConfig:
    enabled: bool = True
    pause_short_ms: int = 450
    pause_medium_ms: int = 800
    pause_long_ms: int = 1600
    max_sentence_chars: int = 60
    max_buffer_chars: int = 180
    max_wait_ms: int = 8000

    def normalized(self) -> "SegmenterConfig":
        """把用户配置夹到安全范围，并保证 短 < 中 < 长、缓冲上限大于单句上限。"""
        def _clamp(v, lo, hi, default):
            try:
                v = int(v)
            except Exception:
                v = default
            return max(lo, min(hi, v))

        short = _clamp(self.pause_short_ms, 100, 1500, 450)
        medium = _clamp(self.pause_medium_ms, 200, 3000, 800)
        long = _clamp(self.pause_long_ms, 500, 8000, 1600)
        if medium <= short:
            medium = min(short + 50, 3500)
        if long <= medium:
            long = min(medium + 100, 9000)
        ms = _clamp(self.max_sentence_chars, 20, 160, 60)
        mb = _clamp(self.max_buffer_chars, ms + 10, 500, max(180, ms + 20))
        mw = _clamp(self.max_wait_ms, 1500, 30000, 8000)
        return SegmenterConfig(
            enabled=bool(self.enabled),
            pause_short_ms=short,
            pause_medium_ms=medium,
            pause_long_ms=long,
            max_sentence_chars=ms,
            max_buffer_chars=mb,
            max_wait_ms=mw,
        )

    @staticmethod
    def from_mapping(getter: Any) -> "SegmenterConfig":
        """从 Config / _LiveConfig 读取 live.segment.*；旧配置缺省自动用默认值。

        注意 _LiveConfig.get("segment.x") 会自动加 "live." 前缀，而全局 Config 需要完整路径；
        这里依次尝试三种写法，兼容两种配置对象与普通 dict。
        """
        missing = object()

        def g(key: str, default: Any) -> Any:
            for path in (f"live.segment.{key}", f"segment.{key}", key):
                try:
                    v = getter.get(path, missing)
                except Exception:
                    v = missing
                if v is not missing and v is not None:
                    return v
            if isinstance(getter, dict):
                node = getter
                for part in ("live", "segment", key):
                    node = node.get(part) if isinstance(node, dict) else None
                if node is not None:
                    return node
            return default

        default = SegmenterConfig()
        return SegmenterConfig(
            enabled=bool(g("enabled", default.enabled)),
            pause_short_ms=g("pause_short_ms", default.pause_short_ms),
            pause_medium_ms=g("pause_medium_ms", default.pause_medium_ms),
            pause_long_ms=g("pause_long_ms", default.pause_long_ms),
            max_sentence_chars=g("max_sentence_chars", default.max_sentence_chars),
            max_buffer_chars=g("max_buffer_chars", default.max_buffer_chars),
            max_wait_ms=g("max_wait_ms", default.max_wait_ms),
        ).normalized()


@dataclass
class SentenceFinal:
    """已确认的完整句（交给翻译队列与字幕 UI）。"""
    sid: str
    text: str
    seq: int
    lang: str
    t0: float = 0.0
    t1: float = 0.0
    reason: str = ""          # punct / semantic / pause_long / max_len / max_wait / buffer_limit
    session: int = 0
    extras: dict = field(default_factory=dict)


def merge_overlap(a: str, b: str) -> str:
    """合并相邻 ASR 片段：若 b 开头与 a 结尾重叠 ≥2 字符则去掉重复，避免「今天天气非常好非常好…」。"""
    a = normalize_asr_text(a)
    b = normalize_asr_text(b)
    if not a:
        return b
    if not b:
        return a
    if b == a:
        return a
    if b.startswith(a) and len(a) >= 2:
        return b
    maxk = min(len(a), len(b))
    for k in range(maxk, 1, -1):
        if a[-k:] == b[:k]:
            merged = a + b[k:]
            return _join_space(merged, a, b)
    # 后缀重叠之外，若 b 完全被 a 包含为后缀（如重复半句）也去掉
    if a.endswith(b):
        return a
    return a + _sep(a, b) + b


def _sep(a: str, b: str) -> str:
    if a and b and a[-1].isascii() and a[-1].isalnum() and b[0].isascii() and b[0].isalnum():
        return " "
    return ""


def _join_space(merged: str, a: str, b: str) -> str:
    # 去掉重叠后若两边都是英文词且直接相连（少见）补空格；重叠本身不补空格
    return merged


class SentenceSegmenter:
    """句子边界状态机。

    核心规则（所有阈值来自 SegmenterConfig）：
      停顿 < 短         : 继续等待，保留缓存（强标点仍会立即切出）
      短 ≤ 停顿 < 中    : 仅强句末标点才提交（弱标点不算）
      中 ≤ 停顿 < 长    : 句子语法完整（sentence_complete）才提交，否则继续等下一段合并
      停顿 ≥ 长         : 优先提交当前文本（先按语义边界切句），避免内容丢失/无限等待
      长度 ≥ 单句上限   : 优先语义/小句边界切出前缀，剩余文本保留
      长度 > 缓冲上限   : 循环切出直到缓冲回到安全范围
      等待 ≥ 最大等待   : 提交当前文本（超长时按语义边界切前缀，保留剩余）
    同一句话被 ASR 多次修订时由调用方传 revision=True 替换 pending；不同 VAD 段之间
    重叠文本由 merge_overlap 去重。两句之间优先按实际停顿/ASR 强标点/语义结尾分句，
    不按固定字数硬切。
    """

    def __init__(self, cfg: SegmenterConfig | None = None, now_fn=None):
        self.cfg = (cfg or SegmenterConfig()).normalized()
        self._now = now_fn or time.monotonic
        self._lock = threading.RLock()
        self._session = 0
        self._seq = 0
        self._pending: str = ""
        self._pending_t0: float | None = None
        self._pending_t1: float | None = None
        self._pending_since: float | None = None
        self._pending_updated: float | None = None
        self._pending_pause_ms: float = 0.0
        self._speech_active = False
        self._history: deque[str] = deque(maxlen=12)
        self.stats: dict[str, Any] = {
            "feed_calls": 0, "poll_calls": 0, "commits": 0, "flushes": 0,
            "max_pending_len": 0, "last_reason": "", "total_committed_chars": 0,
            "total_processing_ms": 0.0,
        }

    # ------------------------------------------------------------------ 属性
    @property
    def session_gen(self) -> int:
        with self._lock:
            return self._session

    @property
    def pending_text(self) -> str:
        with self._lock:
            return self._pending

    @property
    def has_pending(self) -> bool:
        with self._lock:
            return bool(self._pending)

    @property
    def pending_len(self) -> int:
        with self._lock:
            return len(self._pending)

    @property
    def phase(self) -> str:
        """idle（无缓存） / stable（ASR 已给出最终文本，等待句界确认）。"""
        with self._lock:
            return "stable" if self._pending else "idle"

    def recent_sentences(self) -> list[str]:
        with self._lock:
            return list(self._history)

    def pending_span(self) -> tuple[float, float] | None:
        with self._lock:
            if not self._pending:
                return None
            return self._pending_t0 or 0.0, self._pending_t1 or 0.0

    # ------------------------------------------------------------------ 生命周期
    def reset(self, now: float | None = None) -> None:
        """停止 / 暂停 / 新会话：丢弃未提交文本、历史与序号；旧会话代际 +1。"""
        with self._lock:
            self._session += 1
            self._seq = 0
            self._pending = ""
            self._pending_t0 = self._pending_t1 = None
            self._pending_since = self._pending_updated = None
            self._pending_pause_ms = 0.0
            self._speech_active = False
            self._history.clear()

    # ------------------------------------------------------------------ 事件输入
    def on_speech_start(self, pause_before_ms: float, now: float | None = None) -> list[SentenceFinal]:
        """Pipeline 检测到 VAD 语音重新开始时调用（携带上一段语音结束到本次语音开始的实际静音时长）。

        这样即使新的 Final ASR 还没返回，上一段留下的完整句也能立刻提交翻译，不必等下一整段识别完。
        """
        with self._lock:
            self._speech_active = True
            if not self._pending:
                return []
            return self._commit_by_pause(float(pause_before_ms or 0.0), self._ts(now), incoming=True)

    def feed(
        self,
        text: Any,
        *,
        t0: float = 0.0,
        t1: float = 0.0,
        pause_before_ms: float = 0.0,
        pause_after_ms: float | None = None,
        forced: bool = False,
        revision: bool = False,
        now: float | None = None,
    ) -> list[SentenceFinal]:
        """喂入一次 ASR Final 文本（或流式修订），返回本次确认提交的完整句列表。

        - revision=True：表示这是同一句话的最新修订结果，直接替换 pending 文本；
        - revision=False：表示新的一段语音文本，先按 pause_before_ms 处理旧 pending，
          再与 pending 做重叠去重后合并；
        - pause_after_ms：本段语音结束后 VAD 已包含的尾部静音（用于立即判断完整句/长停顿）；
        - forced：VAD 因 max_speech 强制切段（不代表句子结束；短文本会保留等待下一段拼接）。
        """
        now = self._ts(now)
        t = normalize_asr_text(text)
        if not t:
            return []
        started = time.perf_counter()
        with self._lock:
            self.stats["feed_calls"] += 1
            self._speech_active = False
            commits: list[SentenceFinal] = []

            if revision:
                if not self._pending:
                    self._start_pending(t, t0, t1, now)
                else:
                    self._pending = t
                    self._pending_t0 = min(self._pending_t0 or t0, t0) if t0 else self._pending_t0
                    self._pending_t1 = max(self._pending_t1 or t1, t1) if t1 else self._pending_t1
                    self._pending_updated = now
                self._pending_pause_ms = max(0.0, float(pause_after_ms or 0.0))
            else:
                # 新的一段语音：先结算旧 pending（若调用方没在语音开始时先结算）
                if self._pending:
                    commits.extend(self._commit_by_pause(float(pause_before_ms or 0.0), now, incoming=True))
                if self._pending:
                    merged = merge_overlap(self._pending, t)
                    if merged != self._pending:
                        self._pending = merged
                    self._pending_t1 = max(self._pending_t1 or t1, t1) if t1 else self._pending_t1
                    if self._pending_t0 is None:
                        self._pending_t0 = t0
                    self._pending_updated = now
                    self._pending_pause_ms = max(0.0, float(pause_after_ms or 0.0))
                else:
                    self._start_pending(t, t0, t1, now)
                    self._pending_pause_ms = max(0.0, float(pause_after_ms or 0.0))

            # 1) 强标点完整句：立即切出（支持一次 ASR 输出多句）
            if self._pending:
                complete, rem = split_complete_prefix(self._pending)
                if complete:
                    lang = detect_lang(self._pending)
                    t0_, t1_ = self._pending_t0, self._pending_t1
                    for piece in complete:
                        fin = self._make_final(piece, "punct", t0_, t1_, now, lang)
                        if fin:
                            commits.append(fin)
                    self._pending = rem
                    if not self._pending:
                        self._clear_pending()
                    else:
                        # 剩余是当前 ASR 片段里尚未结束的尾巴：开启新的 pending 等待窗口
                        self._pending_t0 = t0
                        self._pending_t1 = t1
                        self._pending_since = now
                        self._pending_updated = now
                        self._pending_pause_ms = max(0.0, float(pause_after_ms or 0.0))

            # 2) 长度 / 缓冲 / 最大等待限制
            if self._pending:
                self._enforce_limits(commits, forced=forced, now=now)

            # 3) 尾部静音已经足够长（例如 VAD 段切出时已包含 350ms 静音，或直接喂 800ms）
            if self._pending and pause_after_ms is not None:
                commits.extend(self._commit_by_pause(self._pending_pause_ms, now, incoming=False))

            self._track_len()
            self.stats["total_processing_ms"] += (time.perf_counter() - started) * 1000.0
            return commits

    def poll(self, silence_ms: float | None = None, now: float | None = None) -> list[SentenceFinal]:
        """静音期间周期调用：silence_ms 为距离上一段语音结束的当前静音时长。

        达到中停顿且语法完整，或达到长停顿，即提交；有超长/超时也会在这里切出。
        """
        now = self._ts(now)
        started = time.perf_counter()
        with self._lock:
            self.stats["poll_calls"] += 1
            if not self._pending:
                return []
            commits: list[SentenceFinal] = []
            eff = self._pending_pause_ms
            if silence_ms is not None:
                eff = max(eff, float(silence_ms))
            commits.extend(self._commit_by_pause(eff, now, incoming=False))
            if self._pending:
                self._enforce_limits(commits, forced=False, now=now)
            self._track_len()
            self.stats["total_processing_ms"] += (time.perf_counter() - started) * 1000.0
            return commits

    # ------------------------------------------------------------------ 内部实现
    def _ts(self, now: float | None) -> float:
        return float(self._now() if now is None else now)

    def _start_pending(self, text: str, t0: float, t1: float, now: float) -> None:
        self._pending = text
        self._pending_t0 = t0
        self._pending_t1 = t1
        self._pending_since = now
        self._pending_updated = now
        self._pending_pause_ms = 0.0

    def _clear_pending(self) -> None:
        self._pending = ""
        self._pending_t0 = self._pending_t1 = None
        self._pending_since = self._pending_updated = None
        self._pending_pause_ms = 0.0

    def _track_len(self) -> None:
        if len(self._pending) > self.stats.get("max_pending_len", 0):
            self.stats["max_pending_len"] = len(self._pending)

    def _new_sid(self) -> str:
        return uuid.uuid4().hex[:8]

    def _make_final(self, text: str, reason: str, t0, t1, now: float,
                    lang: str | None = None) -> SentenceFinal | None:
        text = normalize_asr_text(text)
        if not text:
            return None
        sid = self._new_sid()
        seq = self._seq
        self._seq += 1
        fin = SentenceFinal(
            sid=sid, text=text, seq=seq, lang=lang or detect_lang(text),
            t0=float(t0 or 0.0), t1=float(t1 or 0.0), reason=reason, session=self._session,
        )
        self._history.append(text)
        self.stats["commits"] = int(self.stats.get("commits", 0)) + 1
        self.stats["total_committed_chars"] = int(self.stats.get("total_committed_chars", 0)) + len(text)
        self.stats["last_reason"] = reason
        return fin

    def _commit_by_pause(self, pause_ms: float, now: float, incoming: bool) -> list[SentenceFinal]:
        """按分级停顿策略决定是否提交当前 pending；不满足条件时保持等待。"""
        if not self._pending:
            return []
        cfg = self.cfg
        p = max(float(pause_ms or 0.0), 0.0)
        if p < cfg.pause_short_ms:
            return []
        if p < cfg.pause_medium_ms:
            # 短暂–中等之间：只有强句末标点才算确定结束（弱标点不算）
            if not ends_with_strong(self._pending):
                return []
            pieces = [self._pending]
            reason = "punct"
        elif p < cfg.pause_long_ms:
            # 中等停顿：语法完整才提交；否则等待下一段语音合并。
            # 例外：口语里很短的 て形/で形收尾（「待って」「ちょっと待って」）常是完整一句，
            # 若一直等长停顿会平白多拖 0.8 秒；短文本（≤10 字）在中等停顿也提交。
            if not sentence_complete(self._pending):
                short_clause = (
                    len(self._pending) <= 10
                    and self._pending.rstrip("。！？!?…」』）)）").endswith(("て", "で"))
                )
                if not short_clause:
                    return []
            pieces = semantic_split(self._pending, max_sentence_chars=cfg.max_sentence_chars)
            reason = "semantic"
            self.stats["flushes"] = int(self.stats.get("flushes", 0)) + 1
        else:
            # 较长停顿：优先提交当前完整语句（按语义边界拆成多句，不丢内容）
            pieces = semantic_split(self._pending, max_sentence_chars=cfg.max_sentence_chars)
            reason = "pause_long"
            self.stats["flushes"] = int(self.stats.get("flushes", 0)) + 1
        if not pieces:
            pieces = [self._pending]
        lang = detect_lang(self._pending)
        t0, t1 = self._pending_t0, self._pending_t1
        out = []
        for piece in pieces:
            fin = self._make_final(piece, reason, t0, t1, now, lang)
            if fin:
                out.append(fin)
        self._clear_pending()
        return out

    def _enforce_limits(self, commits: list[SentenceFinal], forced: bool, now: float) -> None:
        cfg = self.cfg
        # 等待过久：必须提交（超长时按语义边界切前缀并保留剩余）
        while self._pending and self._pending_since is not None and \
                (now - self._pending_since) * 1000.0 >= cfg.max_wait_ms:
            lang = detect_lang(self._pending)
            if len(self._pending) <= cfg.max_sentence_chars:
                fin = self._make_final(self._pending, "max_wait", self._pending_t0, self._pending_t1, now, lang)
                if fin:
                    commits.append(fin)
                self._clear_pending()
                self.stats["flushes"] = int(self.stats.get("flushes", 0)) + 1
                break
            prefix, rem = split_prefix_semantic(self._pending, lang, cfg.max_sentence_chars)
            if not prefix:
                break
            t0, t1 = self._pending_t0, self._pending_t1
            fin = self._make_final(prefix, "max_wait", t0, t1, now, lang)
            if fin:
                commits.append(fin)
            self.stats["flushes"] = int(self.stats.get("flushes", 0)) + 1
            if rem:
                self._pending = rem
                self._pending_since = now
                self._pending_updated = now
            else:
                self._clear_pending()

        # 超出缓冲上限：循环语义切前缀，直到回到上限内（绝不无限积累）
        while len(self._pending) > cfg.max_buffer_chars:
            lang = detect_lang(self._pending)
            prefix, rem = split_prefix_semantic(self._pending, lang, cfg.max_sentence_chars)
            if not prefix or not rem:
                # 理论上不会发生；兜底硬切到 max_sentence_chars
                prefix, rem = split_prefix_semantic(self._pending, lang, cfg.max_sentence_chars,
                                                    min_chars=2)
                if not prefix or not rem:
                    break
            t0, t1 = self._pending_t0, self._pending_t1
            fin = self._make_final(prefix, "buffer_limit", t0, t1, now, lang)
            if fin:
                commits.append(fin)
            self._pending = rem
            self._pending_since = now
            self._pending_updated = now

        # 达到单句长度上限：语义切前缀，剩余保留继续积累
        while len(self._pending) >= cfg.max_sentence_chars:
            lang = detect_lang(self._pending)
            if len(self._pending) == cfg.max_sentence_chars:
                # 正好到上限：按语义完整句提交；若有多个语义句一并提交
                pieces = semantic_split(self._pending, max_sentence_chars=cfg.max_sentence_chars)
                t0, t1 = self._pending_t0, self._pending_t1
                for piece in (pieces or [self._pending]):
                    fin = self._make_final(piece, "max_len", t0, t1, now, lang)
                    if fin:
                        commits.append(fin)
                self._clear_pending()
                break
            prefix, rem = split_prefix_semantic(self._pending, lang, cfg.max_sentence_chars)
            if not prefix or not rem:
                # 无可行切点：兜底取前半（保证进度）
                k = max(1, len(self._pending) // 2)
                prefix, rem = self._pending[:k].strip(), self._pending[k:].strip()
            t0, t1 = self._pending_t0, self._pending_t1
            fin = self._make_final(prefix, "max_len", t0, t1, now, lang)
            if fin:
                commits.append(fin)
            if not rem:
                self._clear_pending()
                break
            self._pending = rem
            self._pending_since = now
            self._pending_updated = now