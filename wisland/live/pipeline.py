# -*- coding: utf-8 -*-
"""主流水线：音频采集 → 静音检测断句 → 流式出字 → 整句高精度校对 → 翻译。"""
from __future__ import annotations

import collections
import queue
import threading
import time
import uuid
from concurrent.futures import ThreadPoolExecutor

import numpy as np
from PySide6 import QtCore

from .paths import MODELS
from .asr import FinalASR
from .audio import AudioCapture, normalize_gain
from .segment import Segment
from .segmenter import (
    SegmenterConfig,
    SentenceFinal,
    SentenceSegmenter,
    merge_overlap,
    normalize_asr_text,
)
from .translate import Translator, TranslationCancelled, TranslationStream

# 草稿重识别最多占用这么多比例的墙钟时间，剩下的留给整句校对和翻译；
# 一句话越长，重识别一次越慢，草稿就会自动跟着放慢（否则会越跑越卡）。
DRAFT_CPU_BUDGET = 0.5
# 实时草稿译文每跑 1 秒，至少留这么多秒的间隔。
# 云端 API 可以并发、整句翻译不排在草稿后面，这里只留 1.0 倍节奏做节流。
LIVE_DUTY_GAP = 1.0


def _draft_differs(old: str, new: str, min_new: int) -> bool:
    """滚动草稿是整段重识别，文字不只变长，还会改写/变短。

    只按「长度增长」判断会漏掉大量更新（比如前面改写一两个字、长度没变）。
    这里按公共子序列算「真的改了多少字」，改写或增长达到 min_new 才算有新信息。
    """
    if not new:
        return False
    if not old:
        return True
    if new == old:
        return False
    if len(new) - len(old) >= min_new:
        return True
    # 仅当长度差不够时才做细粒度比较（草稿很短，开销可忽略）
    n, m = len(old), len(new)
    prev = [0] * (m + 1)
    for i in range(1, n + 1):
        cur = [0] * (m + 1)
        oc = old[i - 1]
        for j in range(1, m + 1):
            cur[j] = prev[j - 1] + 1 if oc == new[j - 1] else (prev[j] if prev[j] >= cur[j - 1] else cur[j - 1])
        prev = cur
    changed = max(n, m) - prev[m]
    return changed >= max(1, min_new)


class Pipeline(QtCore.QThread):
    """在后台线程中运行整条识别翻译流水线。"""

    sig_status = QtCore.Signal(str)
    sig_error = QtCore.Signal(str)
    sig_partial = QtCore.Signal(str)             # 流式日语文本（空串=清空）
    sig_segment = QtCore.Signal(object)          # Segment 最终日语
    sig_live_zh = QtCore.Signal(str, str)        # (sid, 实时译文增量后的全文)
    sig_final_zh = QtCore.Signal(str, str)       # (sid, 最终译文)
    sig_translate_queue = QtCore.Signal(dict)
    sig_translate_failed = QtCore.Signal(str, str)
    sig_translate_info = QtCore.Signal(dict)     # 本次翻译来自哪个服务/耗时
    sig_level = QtCore.Signal(float)             # 0~1 音量
    sig_stats = QtCore.Signal(dict)              # 统计信息

    def __init__(self, config, parent=None):
        super().__init__(parent)
        self.cfg = config
        self._stop = threading.Event()
        self._pause = threading.Event()
        self._reset_pending = threading.Event()
        self._queue: queue.Queue = queue.Queue(maxsize=200)
        self._capture: AudioCapture | None = None
        self._final_pool = ThreadPoolExecutor(max_workers=1, thread_name_prefix="final-asr")
        self._draft_pool = ThreadPoolExecutor(max_workers=1, thread_name_prefix="draft-asr")
        self._trans_pool = ThreadPoolExecutor(max_workers=4, thread_name_prefix="translate")   # API 可并发
        self._live_pool = ThreadPoolExecutor(max_workers=1, thread_name_prefix="translate-live")
        self._pools_closed = False
        self._translate_gate = threading.Lock()
        self._translation_state_lock = threading.Lock()
        # 正在读 HTTP 的翻译流：stop() 时逐个 cancel()，立刻放开阻塞中的 iter_lines()
        self._active_streams: set = set()
        self._streams_lock = threading.Lock()
        self._pending_final = {}
        self._failed_translations = {}
        self._live_task_inflight = False
        self._last_queue_report = 0.0

        # 运行状态
        self._fed = 0                    # 已处理样本数（16k）
        self._pre_roll: collections.deque = collections.deque(maxlen=18)   # ~0.56s 预卷
        self._raw_frames: collections.deque = collections.deque(maxlen=1250)  # 40 秒原始音频
        self._vad_origin = 0
        self._active = False
        self._utterance: list[np.ndarray] = []
        self._utterance_start = 0.0
        self._partial = ""
        self._last_partial_emitted = ""
        self._last_final_jp: list[str] = []
        self._ctx_lock = threading.Lock()
        self._live = {"gen": 0, "sid": "", "busy": False, "last_req": 0.0, "text": "", "latency": 0.0}
        # 句子级智能断句：独立状态机 + 它当前 pending 文本对应的音频片段缓存
        self._seg = SentenceSegmenter(SegmenterConfig.from_mapping(config))
        self._pending_audio: list[np.ndarray] = []
        self._pending_audio_t0: float | None = None
        self._pending_audio_t1: float | None = None
        self._pending_audio_lock = threading.Lock()
        self._utt_gen = 0                # VAD 语音段代际：只用于让旧草稿任务失效
        self._last_speech_end_fed: int | None = None
        self._prev_speech_end_fed: int | None = None
        self._gap_after_end: dict[int, float] = {}
        self._utt_pause_before_ms = 0.0
        self._last_vad_forced = False
        self._stream = None
        self._draft_engine: FinalASR | None = None
        self._draft_mode = "off"
        self._draft_busy = False
        self._draft_started = 0.0
        self._draft_next_ok = 0.0
        self._final_busy = 0
        self._final: FinalASR | None = None
        self._vad = None
        self._level_counter = 0          # sig_level 降采样计数器
        self._max_segment_samples = 0   # 在 _setup 里初始化，避免热路径每帧读配置
        self._vad_pending = np.zeros(0, dtype=np.float32)
        self._vad_window = 512
        self._queue_warned = False
        # 最近若干句的原始音频（sid → 16k float32），供单词本制作例句音频
        self.clips: collections.OrderedDict = collections.OrderedDict()
        self._clips_lock = threading.Lock()

    # ------------------------------------------------------------- 生命周期
    def _submit(self, pool, fn, *args):
        """往线程池投任务。线程池已经关了就当没这回事——停止瞬间的收尾任务丢掉没关系。"""
        if self._pools_closed:
            return
        try:
            return pool.submit(fn, *args)
        except RuntimeError:      # 池已关闭
            pass

    def _shutdown_pools(self) -> None:
        if self._pools_closed:
            return
        self._pools_closed = True
        pools = (self._final_pool, self._draft_pool, self._trans_pool, self._live_pool)
        for pool in pools:
            try:
                pool.shutdown(wait=False, cancel_futures=True)
            except Exception:  # noqa: BLE001
                pass
        # 有界等待：网络请求最多等 read_timeout，停止/重启/退出都不应被它无限拖住；
        # 线程池内线程会自行结束，不会在这里被杀掉或泄漏。
        deadline = time.monotonic() + 1.2
        for pool in pools:
            for t in list(getattr(pool, "_threads", ())):
                remain = deadline - time.monotonic()
                if remain <= 0:
                    break
                try:
                    t.join(remain)
                except Exception:  # noqa: BLE001
                    pass

    def stop(self, max_wait: float = 1.5) -> None:
        """请求停止。默认不等太久，避免界面在「停止 / 切换设置」时卡住。

        真正的收尾（关线程池、放掉模型）在流水线线程自己退出时做，所以哪怕它还在
        加载模型也不会把任务投进已经关掉的线程池里。
        """
        self._stop.set()
        self._abort_streams()
        try:
            self._seg.reset()
        except Exception:  # noqa: BLE001
            pass
        if self._capture:
            self._capture.stop()
        self.wait(int(max_wait * 1000))

    def _track_stream(self, control) -> None:
        with self._streams_lock:
            self._active_streams.add(control)

    def _untrack_stream(self, control) -> None:
        with self._streams_lock:
            self._active_streams.discard(control)

    def _abort_streams(self) -> None:
        """关掉所有在途的翻译响应，让等待网络返回的线程立刻退出。"""
        with self._streams_lock:
            streams = list(self._active_streams)
        for control in streams:
            try:
                control.cancel()
            except Exception:  # noqa: BLE001
                pass

    def take_clips(self) -> dict:
        """把已识别的音频片段交出去并清空，便于外部只保留片段、放掉整条流水线（模型很占内存）。"""
        with self._clips_lock:
            out = dict(self.clips)
            self.clips.clear()
        return out

    def pause(self, flag: bool) -> None:
        if flag:
            self._pause.set()
        else:
            self._reset_pending.set()
            self._pause.clear()

    # ------------------------------------------------------------- 主循环
    def run(self) -> None:  # noqa: C901
        try:
            try:
                self._setup()
            except Exception as e:  # noqa: BLE001
                self.sig_error.emit(str(e))
                self.sig_status.emit("启动失败")
                return
            if self._stop.is_set():
                return

            self.sig_status.emit("正在聆听…")
            while not self._stop.is_set():
                try:
                    chunk, rms = self._queue.get(timeout=0.2)
                except queue.Empty:
                    self._report_translation_queue()
                    continue
                if self._stop.is_set():
                    break
                if self._pause.is_set():
                    continue
                if self._reset_pending.is_set():
                    self._reset_pending.clear()
                    self._pre_roll.clear()
                    self._active = False
                    self._utterance = []
                    self._vad_pending = np.zeros(0, dtype=np.float32)
                    self._vad.reset()
                    self._vad_origin = self._fed
                    self._raw_frames.clear()
                    if self._stream:
                        self._stream.reset()
                    self._reset_live_state()
                try:
                    self._process_chunk(chunk, rms)
                    self._report_translation_queue()
                except Exception as e:  # noqa: BLE001
                    self.sig_error.emit(f"处理音频出错：{e}")

            # 收尾：如果还有未完成的语音，做最后一次校对
            if self._active and self._utterance:
                self._finalize_utterance()
            self.sig_level.emit(0.0)
        finally:
            if self._capture:
                self._capture.stop()
                self._capture.join(timeout=2.0)
            # finished 代表所有模型工作也已结束。
            self._shutdown_pools()

    # ------------------------------------------------------------- 初始化
    def _setup(self) -> None:
        if self._stop.is_set():
            return
        cfg = self.cfg
        # 0) 先定下整句校对引擎：草稿要不要和它共用同一份模型实例，取决于这里
        engine = "parakeet"
        cloud = {}
        if not FinalASR.available(engine):
            raise FileNotFoundError("日语识别模型不完整，请重新安装软件")
        final_threads = int(cfg.get("asr.final_threads", 6))
        # 1) 实时出字：用唯一模型滚动识别
        want_mode = str(cfg.get("asr.draft_mode", "rolling"))
        if not bool(cfg.get("asr.partial", True)):
            want_mode = "off"
        self._draft_mode = "off"
        if want_mode != "off":
            self.sig_status.emit("正在加载日语识别模型…")
            # 草稿和整句校对共用唯一模型和原生服务进程。
            self._draft_engine = FinalASR("parakeet", num_threads=final_threads)
            self._draft_engine.load()
            self._draft_mode = "rolling"
        # 2) 静音检测
        import sherpa_onnx

        vad_path = MODELS / "silero_vad.onnx"
        if not vad_path.exists():
            raise FileNotFoundError("缺少 silero_vad.onnx，请先运行 scripts/download_models.py")
        vcfg = sherpa_onnx.VadModelConfig()
        vcfg.silero_vad.model = str(vad_path)
        vcfg.silero_vad.window_size = self._vad_window
        vcfg.silero_vad.threshold = float(cfg.get("vad.threshold", 0.5))
        vcfg.silero_vad.min_silence_duration = int(cfg.get("vad.min_silence_ms", 350)) / 1000.0
        vcfg.silero_vad.min_speech_duration = int(cfg.get("vad.min_speech_ms", 200)) / 1000.0
        vcfg.silero_vad.max_speech_duration = float(cfg.get("asr.max_segment_s", 24))
        vcfg.sample_rate = 16000
        vcfg.num_threads = 1
        self._vad = sherpa_onnx.VoiceActivityDetector(vcfg, buffer_size_in_seconds=60)
        # 3) 整句校对引擎（异步预加载）
        if (self._draft_mode == "rolling" and self._draft_engine is not None
                and self._same_engine(self._draft_engine.engine, engine)):
            # 共用上面已经加载好的那一份（草稿 ≠ 校对只是两个用途，模型是同一个）
            self._final = self._draft_engine
        else:
            self._final = FinalASR(engine, num_threads=final_threads, cloud=cloud)
        self._preload_final()
        if self._stop.is_set():
            return
        # 4) 音频采集（模型加载期间用户可能已经点了停止，此时不能再打开设备）
        if self._stop.is_set():
            return
        self.sig_status.emit("正在打开音频设备…")
        self._capture = AudioCapture(
            source=str(cfg.get("audio.source", "loopback")),
            device_name=str(cfg.get("audio.device", "") or ""),
            on_chunk=self._on_audio,
            on_error=lambda m: self.sig_error.emit(m),
            block_ms=int(cfg.get("audio.block_ms", 80)),
            on_status=lambda m: self.sig_status.emit(m),
        )
        self._capture.start()
        self._fed = 0
        self._max_segment_samples = int(cfg.get("asr.max_segment_s", 24)) * 1000 // 80

    @staticmethod
    def _same_engine(a: str, b: str) -> bool:
        """两个角色能不能共用同一份模型实例：同名、而且是 sherpa 系离线模型才行。"""
        if a != b:
            return False
        # wisland 只带 Parakeet（sherpa 离线模型），可以共用
        return True

    def _preload_final(self) -> None:
        try:
            self._final.load()
            self.sig_status.emit("模型就绪，正在聆听…")
        except Exception as e:  # noqa: BLE001
            self.sig_error.emit(f"校对模型加载失败：{e}")
            raise

    # ------------------------------------------------------------- 音频处理
    def _on_audio(self, chunk: np.ndarray, rms: float) -> None:
        try:
            self._queue.put_nowait((chunk, rms))
        except queue.Full:
            if not self._queue_warned:
                self._queue_warned = True
                self.sig_error.emit("音频处理跟不上播放速度，请关闭实时草稿或减少后台程序")

    def _process_chunk(self, chunk: np.ndarray, rms: float) -> None:
        level = min(1.0, max(0.0, (20 * np.log10(rms + 1e-6) + 60) / 60)) if rms > 1e-6 else 0.0
        self._level_counter += 1
        if self._level_counter % 4 == 0:
            self.sig_level.emit(level)
        self._vad_pending = np.concatenate((self._vad_pending, chunk))
        while self._vad_pending.size >= self._vad_window:
            frame = self._vad_pending[:self._vad_window]
            self._vad_pending = self._vad_pending[self._vad_window:]
            self._process_frame(frame)

    def _process_frame(self, frame: np.ndarray) -> None:
        now = time.time()
        self._fed += frame.size
        self._raw_frames.append(frame.copy())
        # VAD 以固定窗口运行。整句必须使用 VAD 保存的音频，不能把队列直接 pop 掉。
        self._vad.accept_waveform(normalize_gain(frame, max_gain=6.0))
        speech = bool(self._vad.is_speech_detected())
        if speech and not self._active:
            # 实际静音间隔 = 上一段语音结束（最后一个语音样本）→ 本帧语音开始
            pause_before_ms = 0.0
            if self._last_speech_end_fed is not None:
                pause_before_ms = max(0.0, (self._fed - frame.size - self._last_speech_end_fed) / 16.0)
                # 记住「上一段语音结束后实际静音多长」：若上一段 ASR 很慢、下一段语音已经开始才返回，
                # 这就能作为上一段的 pause_after 交断句模块判断（避免完整句一直拖到下一段识别完）
                self._gap_after_end[self._last_speech_end_fed] = pause_before_ms
                while len(self._gap_after_end) > 24:
                    self._gap_after_end.pop(next(iter(self._gap_after_end)))
            self._utt_pause_before_ms = pause_before_ms
            self._active = True
            self._utterance = list(self._pre_roll)
            self._utterance_start = (self._fed - frame.size - sum(c.size for c in self._pre_roll)) / 16000
            self._utt_gen += 1
            self._ensure_live_sid()
            # 新的语音已经开始：先把上一段留下的完整句提交翻译（不必等这一整段识别完）
            try:
                committed = self._seg.on_speech_start(pause_before_ms, now=time.monotonic())
            except Exception:  # noqa: BLE001
                committed = []
            if committed:
                audio = self._take_pending_audio(for_commit=not self._seg.has_pending)
                self._emit_committed(committed, audio)
            # 第一份草稿不用等满一个完整周期：ASR 很快，早一点出草稿，实时译文跟着早一点出现
            self._draft_next_ok = now + min(0.25, int(self.cfg.get('asr.draft_interval_ms', 900)) / 1000.0)
        if self._active:
            self._utterance.append(frame)
        self._pre_roll.append(frame)
        if self._draft_mode == 'streaming' and self._stream is not None:
            text = self._stream.feed(frame)
            if text is not None and text != self._partial:
                self._partial = text
                self._emit_partial_visible(now)
        while not self._vad.empty():
            segment = self._vad.front
            # VAD 接收的逐帧增益音频只用于检测；识别必须使用原始录音。
            # 否则每 32ms 一次的独立放大会改变音色，并放大停顿里的背景噪声。
            history = np.concatenate(self._raw_frames)
            history_start = self._fed - history.size
            segment_start = self._vad_origin + segment.start
            seg_end_abs = segment_start + len(segment.samples)
            trailing_ms = max(0.0, (self._fed - seg_end_abs) / 16.0)
            max_s = float(self.cfg.get("asr.max_segment_s", 24))
            forced = bool(speech) or (len(segment.samples) / 16000.0 >= max_s - 0.1)
            begin = max(history_start, segment_start - 6400)
            end = min(self._fed, seg_end_abs + 2560)
            audio = history[begin-history_start:end-history_start].copy()
            start = begin / 16000.0
            pause_before_ms = self._utt_pause_before_ms
            self._last_speech_end_fed = seg_end_abs
            self._vad.pop()
            self._finalize_utterance(audio=audio, start=start, meta={
                "t0": start,
                "t1": seg_end_abs / 16000.0,
                "trailing_ms": trailing_ms,
                "pause_before_ms": pause_before_ms,
                "forced": forced,
                "seg_end_abs": seg_end_abs,
                "session": self._seg.session_gen,
                "utt_gen": self._utt_gen,
            })
        # 静音期间持续推进断句状态机：达到中/长停顿就提交完整句，不必等下一段语音
        if not self._active and self._seg.has_pending:
            self._poll_segmenter()
        if self._active:
            self._maybe_rolling_draft(now)
            # 实时翻译必须按时间持续驱动：以前只在「草稿文本变化」时才尝试，
            # 若上一次请求完成得不巧（完成时草稿已更新、之后没有再变），
            # 或草稿被整句校对短暂挡住，实时译文就会一直停在旧内容上。
            self._maybe_live_translate(now)

    # ------------------------------------------------------------- 断句/显示辅助
    def _bump_live_sentence(self) -> None:
        """确认了一句（或重置会话）：旧草稿译文立刻过期，后续草稿使用新的 L sid。"""
        live = self._live
        live["gen"] += 1
        live.update(sid=f"L{live['gen']}", busy=False, last_req=0.0, text="")

    def _ensure_live_sid(self) -> None:
        if not self._live.get("sid"):
            self._bump_live_sentence()

    def _reset_live_state(self) -> None:
        """暂停恢复 / 清空上下文 / 新会话：丢弃未提交文本、草稿与旧翻译任务。"""
        self._seg.reset()
        self._utt_gen += 1
        self._partial = ""
        self._last_partial_emitted = ""
        self.sig_partial.emit("")
        with self._pending_audio_lock:
            self._pending_audio = []
            self._pending_audio_t0 = None
            self._pending_audio_t1 = None
        self._last_speech_end_fed = None
        self._prev_speech_end_fed = None
        self._gap_after_end.clear()
        self._utt_pause_before_ms = 0.0
        with self._ctx_lock:
            self._last_final_jp.clear()
        self._bump_live_sentence()

    def _visible_partial(self) -> str:
        """当前屏幕上正在形成的句子：未提交的 pending 尾部 + 本段滚动草稿。"""
        draft = self._partial.strip()
        pending = self._seg.pending_text.strip()
        if pending and draft:
            return merge_overlap(pending, draft)
        return pending or draft

    def _emit_partial_visible(self, now: float | None = None) -> str:
        visible = self._visible_partial()
        if visible != self._last_partial_emitted:
            self._last_partial_emitted = visible
            self.sig_partial.emit(visible)
            if visible:
                self._maybe_live_translate(time.time() if now is None else now)
        return visible

    def _take_pending_audio(self, for_commit: bool = True) -> np.ndarray | None:
        with self._pending_audio_lock:
            chunks = list(self._pending_audio)
            if for_commit:
                self._pending_audio = []
                self._pending_audio_t0 = None
                self._pending_audio_t1 = None
        if not chunks:
            return None
        if len(chunks) == 1:
            return chunks[0]
        return np.concatenate(chunks)

    def _poll_segmenter(self) -> None:
        if self._stop.is_set() or not self._seg.has_pending:
            return
        if self._last_speech_end_fed is None:
            return
        silence_ms = max(0.0, (self._fed - self._last_speech_end_fed) / 16.0)
        try:
            finals = self._seg.poll(silence_ms=silence_ms, now=time.monotonic())
        except Exception:  # noqa: BLE001
            finals = []
        if not finals:
            return
        audio = self._take_pending_audio(for_commit=not self._seg.has_pending)
        self._emit_committed(finals, audio)

    def _emit_committed(self, finals: list[SentenceFinal], audio: np.ndarray | None = None,
                        result=None) -> None:
        """把断句模块确认的完整句按顺序送入字幕显示与最终翻译队列。"""
        if not finals or self._stop.is_set():
            return
        session_now = self._seg.session_gen
        emitted = False
        for fin in finals:
            if self._stop.is_set():
                return
            if fin.session != session_now:
                continue        # 会话已重置：旧代际的结果丢弃，不污染新会话
            with self._ctx_lock:
                context = self._context_lines()
                self._last_final_jp.append(fin.text)
                if len(self._last_final_jp) > 8:
                    del self._last_final_jp[:-8]
            if audio is not None and getattr(audio, "size", 0) > 0:
                with self._clips_lock:
                    self.clips[fin.sid] = audio
                    while len(self.clips) > 80:
                        self.clips.popitem(last=False)
            seg = Segment(sid=fin.sid, jp=fin.text, t0=fin.t0, t1=fin.t1)
            if result is not None:
                seg.asr_seconds = getattr(result, "seconds", 0.0)
                seg.rtf = getattr(result, "rtf", 0.0)
            self.sig_segment.emit(seg)
            if self.cfg.get("translate.enabled", True):
                self.enqueue_translation(fin.sid, fin.text, context)
            emitted = True
        if emitted:
            # 已确认句子的实时草稿译文过期；后续句子使用新的 L sid
            self._bump_live_sentence()

    def _finalize_utterance(self, keep_active: bool = False,
                            audio: np.ndarray | None = None, start: float | None = None,
                            meta: dict | None = None) -> None:
        if audio is None:
            audio = np.concatenate(self._utterance) if self._utterance else np.zeros(0, dtype=np.float32)
        live_text = self._partial
        self._utterance = []
        self._active = keep_active
        self._partial = ''
        self._last_partial_emitted = ''
        self._utt_gen += 1       # 本段滚动草稿失效（但不结束句子级 L sid，pending 可能跨 VAD 段）
        self.sig_partial.emit('')
        self._draft_next_ok = 0.0
        if self._stream is not None:
            self._stream.reset()
        if audio.size < 4000 or self._stop.is_set():
            return
        meta = dict(meta or {})
        if "session" not in meta:
            meta["session"] = self._seg.session_gen
        t0 = self._utterance_start if start is None else start
        t1 = meta.get("t1")
        if t1 is None:
            t1 = t0 + audio.size / 16000.0
        meta.setdefault("t0", t0)
        meta.setdefault("t1", t1)
        seg = Segment(sid=uuid.uuid4().hex[:8], jp='', t0=t0, t1=t1, live_jp=live_text)
        self._submit(self._final_pool, self._run_final, seg, audio, meta)

    def _run_final(self, seg: Segment, audio: np.ndarray, meta: dict | None = None) -> None:
        meta = meta or {}
        session = meta.get("session")
        if self._stop.is_set() or (session is not None and session != self._seg.session_gen):
            return
        self._final_busy += 1
        try:
            try:
                with self._ctx_lock:
                    context = ("\n".join(self._last_final_jp[-3:])
                               if self.cfg.get("asr.context_prompt", True) else "")
                result = self._final.transcribe(audio, context)
            except Exception as e:  # noqa: BLE001
                self.sig_error.emit(f"整句识别失败：{e}")
                return
            if self._stop.is_set() or (session is not None and session != self._seg.session_gen):
                return          # 停止 / 暂停重置时仍在途的旧 ASR 结果丢弃
            self._emit_final(seg, result, audio, meta)
        finally:
            self._final_busy -= 1

    def get_clip(self, sid: str):
        with self._clips_lock:
            return self.clips.get(sid)

    def _emit_final(self, seg: Segment, result, audio: np.ndarray | None = None,
                    meta: dict | None = None) -> None:
        meta = meta or {}
        session = meta.get("session")
        if session is not None and session != self._seg.session_gen:
            return
        text = normalize_asr_text(getattr(result, "text", ""))
        if self._stop.is_set():
            return
        if not text:
            self.sig_partial.emit("")
            return
        self.sig_stats.emit({"rtf": round(result.rtf, 2), "asr_ms": int(result.seconds * 1000),
                             "audio_s": round(result.audio_seconds, 1)})
        if not self._seg.cfg.enabled:
            self._emit_legacy_segment(seg, text, audio, result)
            return
        # 当前 ASR 段音频与 pending 尾部对应的旧音频拼起来，作为本批完整句的例句音频
        with self._pending_audio_lock:
            chunks = list(self._pending_audio)
            base_t0 = self._pending_audio_t0
            base_t1 = self._pending_audio_t1
        if audio is not None:
            combined_chunks = chunks + [audio]
            all_audio = np.concatenate(combined_chunks) if len(combined_chunks) > 1 else audio
        else:
            all_audio = (np.concatenate(chunks) if len(chunks) > 1 else (chunks[0] if chunks else None))
        t0 = meta.get("t0", seg.t0)
        t1 = meta.get("t1", seg.t1)
        now = time.monotonic()
        gap_key = meta.get("seg_end_abs")
        gap_after = float(self._gap_after_end.pop(gap_key, 0.0)) if gap_key is not None else 0.0
        pause_after = max(float(meta.get("trailing_ms", 0.0) or 0.0), gap_after)
        try:
            finals = self._seg.feed(
                text,
                t0=float(t0 or 0.0), t1=float(t1 or 0.0),
                pause_before_ms=float(meta.get("pause_before_ms", 0.0) or 0.0),
                pause_after_ms=pause_after,
                forced=bool(meta.get("forced", False)),
                now=now,
            )
        except Exception as e:  # noqa: BLE001
            self.sig_error.emit(f"智能断句失败：{e}")
            # 断句模块异常时兜底：按旧逻辑把这段直接作为一句提交，避免字幕丢失
            self._emit_legacy_segment(seg, text, audio, result)
            return
        # 断句期间会话被重置：整批结果属于旧会话，丢弃
        if session is not None and session != self._seg.session_gen:
            return
        with self._pending_audio_lock:
            if self._seg.has_pending:
                # 只保留最近的若干段音频（通常 1~2 段），避免超长句子无限占用内存
                self._pending_audio = (chunks + ([audio] if audio is not None else []))[-6:]
                self._pending_audio_t0 = base_t0 if base_t0 is not None else t0
                self._pending_audio_t1 = t1
            else:
                self._pending_audio = []
                self._pending_audio_t0 = None
                self._pending_audio_t1 = None
        if finals:
            self._emit_committed(finals, all_audio, result=result)
            # 提交后若仍有未完成尾巴，不立刻用 sig_partial 顶掉刚提交句子的译文（避免界面误判换句）；
            # 尾巴会在下一段草稿/语音开始时与草稿合并显示，或在静默中提交。
        else:
            pending_text = self._seg.pending_text
            if pending_text:
                self._last_partial_emitted = pending_text
                self.sig_partial.emit(pending_text)

    def _emit_legacy_segment(self, seg: Segment, text: str, audio: np.ndarray | None, result) -> None:
        """关闭句子级断句（live.segment.enabled=false）时保持旧行为：一段 ASR = 一句。"""
        seg.jp = text
        seg.asr_seconds = getattr(result, "seconds", 0.0)
        seg.rtf = getattr(result, "rtf", 0.0)
        if audio is not None and getattr(audio, "size", 0) > 0:
            with self._clips_lock:
                self.clips[seg.sid] = audio
                while len(self.clips) > 80:
                    self.clips.popitem(last=False)
        with self._ctx_lock:
            context = self._context_lines()
            self._last_final_jp.append(text)
            if len(self._last_final_jp) > 8:
                del self._last_final_jp[:-8]
        self.sig_segment.emit(seg)
        if self.cfg.get("translate.enabled", True):
            self.enqueue_translation(seg.sid, text, context)
        self._bump_live_sentence()

    # ------------------------------------------------------------- 滚动草稿
    def _maybe_rolling_draft(self, now: float) -> None:
        if self._draft_mode != "rolling" or self._draft_engine is None or self._draft_busy:
            return
        if self._final_busy:
            return          # 整句校对才是要用的结果，草稿先让路
        if now < self._draft_next_ok:
            return
        total = sum(len(c) for c in self._utterance)
        if total < int(16000 * 0.7):
            return
        self._draft_busy = True
        self._draft_started = now
        gen = self._utt_gen
        audio = np.concatenate(self._utterance)
        self._submit(self._draft_pool, self._run_draft, gen, audio)

    def _run_draft(self, gen: int, audio: np.ndarray) -> None:
        text = ""
        try:
            result = self._draft_engine.transcribe(audio)
            text = normalize_asr_text(result.text)
        except Exception:  # noqa: BLE001
            text = ""
        finally:
            self._draft_busy = False
            # 这一趟花了多久，下一趟就按比例多等一会儿：草稿最多吃掉 DRAFT_CPU_BUDGET 的时间。
            # （以前是固定 0.6 秒一次，一句话越长重识别越慢，最后会把 CPU 全占满）
            spent = max(0.0, time.time() - self._draft_started)
            interval = int(self.cfg.get("asr.draft_interval_ms", 600)) / 1000.0
            self._draft_next_ok = self._draft_started + max(interval, spent / DRAFT_CPU_BUDGET)
        if not text or gen != self._utt_gen or not self._active or self._final_busy:
            return
        self._partial = text
        self._emit_partial_visible(time.time())

    # ------------------------------------------------------------- 翻译
    def _context_lines(self) -> list[str]:
        n = int(self.cfg.get("translate.context_lines", 3))
        return self._last_final_jp[-n:] if n > 0 else []

    def _report_translation_queue(self, force=False):
        now = time.monotonic()
        if not force and now - self._last_queue_report < 1.0:
            return
        self._last_queue_report = now
        with self._translation_state_lock:
            pending = len(self._pending_final)
            oldest = max(0.0, now - min(self._pending_final.values())) if pending else 0.0
            failed = len(self._failed_translations)
        self.sig_translate_queue.emit({"pending": pending, "oldest_s": round(oldest), "failed": failed})

    def _has_final_pending(self):
        with self._translation_state_lock:
            return bool(self._pending_final)

    def enqueue_translation(self, sid, text, context=None):
        if self._stop.is_set() or not text.strip():
            return
        with self._translation_state_lock:
            if sid in self._pending_final:
                return
            self._pending_final[sid] = time.monotonic()
        self._report_translation_queue(True)
        future = self._submit(self._trans_pool, self._run_translate_final, sid, text, context)
        def finished(_future=None):
            with self._translation_state_lock:
                self._pending_final.pop(sid, None)
            self._report_translation_queue(True)
        if future is None:
            finished()
        else:
            future.add_done_callback(finished)

    def _run_translate_final(self, sid: str, text: str, context: list[str] | None = None) -> None:
        self._translate_final_locked(sid, text, context)

    def _translate_final_locked(self, sid, text, context):
        if self._stop.is_set():
            return
        translator = Translator(self.cfg)
        t0 = time.monotonic()
        error = None
        for attempt in range(2):
            parts = []
            last_emit = [0.0]
            def delta(piece):
                if self._stop.is_set():
                    raise TranslationCancelled()
                parts.append(piece)
                now = time.monotonic()
                if now - last_emit[0] >= 0.04:
                    self.sig_final_zh.emit(sid, ''.join(parts))
                    last_emit[0] = now
            control = TranslationStream(delta, self._stop.is_set,
                                        seconds=max(20.0, min(45.0, len(text) * 0.5)),
                                        read_timeout=5.0)
            self._track_stream(control)
            try:
                control.checkpoint()
                out = translator.translate(text, context or [], on_delta=control)
                control.checkpoint()
                break
            except TranslationCancelled:
                return
            except Exception as exc:
                error = exc
                # Retry the same configured service once; never silently change models.
                if attempt or any(code in str(exc) for code in ("API Key", "余额", "无权限")):
                    with self._translation_state_lock:
                        self._failed_translations[sid] = str(exc)
                    self.sig_translate_failed.emit(sid, str(exc))
                    self.sig_error.emit(f"翻译失败：{exc}")
                    return
                if self._stop.wait(0.2):
                    return
            finally:
                self._untrack_stream(control)
        else:
            return
        if self._stop.is_set():
            return
        with self._translation_state_lock:
            self._failed_translations.pop(sid, None)
        self.sig_final_zh.emit(sid, out)
        self.sig_translate_info.emit({"provider": "deepseek", "seconds": round(time.monotonic() - t0, 1),
                                      "sid": sid, "usage": translator.last_usage})

    def _maybe_live_translate(self, now: float) -> None:
        if not self.cfg.get("translate.live", True) or not self.cfg.get("translate.enabled", True):
            return
        live = self._live
        interval = int(self.cfg.get("translate.live_min_interval_ms", 1100)) / 1000.0
        min_new = int(self.cfg.get("translate.live_min_new_chars", 2))
        text = self._visible_partial().strip()
        if not text or live["busy"]:
            return
        if len(text) < 4:
            return  # 太短的草稿（一两个字）容易翻出乱码，等积累一点再翻
        if not _draft_differs(live["text"], text, min_new):
            return
        # 实测的翻译耗时决定节奏：本地模型一句要 2 秒，那就至少隔 2.4 秒再发下一句，
        # 否则草稿翻译会把本地模型（和 CPU）排满，整句翻译只能排队等 —— 越看越卡。
        gap = max(interval, float(live.get("latency") or 0.0) * LIVE_DUTY_GAP)
        if now - live["last_req"] < gap:
            return
        with self._translation_state_lock:
            if self._live_task_inflight:
                return
            self._live_task_inflight = True
        live["busy"] = True
        live["last_req"] = now
        live["text"] = text
        gen = live["gen"]
        sid = live["sid"]
        if self._submit(self._live_pool, self._run_translate_live, gen, sid, text) is None:
            with self._translation_state_lock:
                self._live_task_inflight = False
            live["busy"] = False

    def _run_translate_live(self, gen: int, sid: str, text: str) -> None:
        shared = False          # API 可并发，草稿不必等整句
        def obsolete():
            return (self._stop.is_set() or self._pause.is_set()
                    or gen != self._live["gen"] or (shared and self._has_final_pending()))
        acquired = False
        ran = False
        t0 = time.monotonic()
        out = ""
        translator = Translator(self.cfg)
        try:
            if obsolete():
                return
            if shared:
                acquired = self._translate_gate.acquire(blocking=False)
                if not acquired or obsolete():
                    return
            ran = True
            parts = []
            last_emit = [0.0]
            def delta(piece):
                parts.append(piece)
                now = time.monotonic()
                if now - last_emit[0] >= 0.04:
                    self.sig_live_zh.emit(sid, ''.join(parts))
                    last_emit[0] = now
            control = TranslationStream(delta, obsolete, seconds=10.0, read_timeout=6.0)
            self._track_stream(control)
            try:
                with self._ctx_lock:
                    ctx = self._context_lines()
                out = translator.translate(text, ctx, on_delta=control)
                control.checkpoint()
            finally:
                self._untrack_stream(control)
            if out and out.count("*") < 4 and "＊＊" not in out:
                self.sig_live_zh.emit(sid, out)
                self.sig_translate_info.emit({"provider": "deepseek", "seconds": round(time.monotonic() - t0, 1),
                                              "live": True, "usage": translator.last_usage})
        except TranslationCancelled:
            pass
        except Exception:
            # Optional preview failures must not stop final translation or occupy the slot forever.
            pass
        finally:
            if acquired:
                self._translate_gate.release()
            with self._translation_state_lock:
                self._live_task_inflight = False
            if gen == self._live["gen"]:
                self._live["busy"] = False
            if ran:
                spent = max(0.0, time.monotonic() - t0)
                old = float(self._live.get("latency") or 0.0)
                self._live["latency"] = spent if old <= 0 else round(old * 0.6 + spent * 0.4, 3)
