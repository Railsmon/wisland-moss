# -*- coding: utf-8 -*-
"""实时字幕服务：包装移植来的 Pipeline，供翻译页和灵动岛收起态使用。"""
from __future__ import annotations

import json
import os
import shutil

from PySide6 import QtCore

from ..core.config import ROOT, cfg, expand
from ..core import netstate


class _LiveConfig:
    """给 Pipeline / Translator 用的配置适配器：读 wisland config.json 的 live.* 节，
    翻译 Key 与 wisland 翻译页共用（translate.api_key，或 translate.import_from 指向的译声配置）。"""

    def get(self, path: str, default=None):
        if path == "translate.api_key":
            return _api_key()
        if path in ("translate.base_url", "translate.model"):
            v = cfg.get(path)
            if v:
                return v
        v = cfg.get("live." + path)
        return default if v is None else v

    def set(self, path, value, save=True):
        cfg.set("live." + path, value, save)


def _api_key() -> str:
    key = str(cfg.get("translate.api_key") or "").strip()
    if key:
        return key
    src = expand(cfg.get("translate.import_from") or "")
    if src and os.path.exists(src):
        try:
            return str(json.load(open(src, encoding="utf-8")).get("translate", {}).get("api_key") or "")
        except Exception:  # noqa: BLE001
            return ""
    return ""


class LiveService(QtCore.QObject):
    status = QtCore.Signal(str)
    error = QtCore.Signal(str)
    partial = QtCore.Signal(str)                 # 正在说的日语（流式草稿）
    segment = QtCore.Signal(str, str)            # (sid, 日语整句)
    live_zh = QtCore.Signal(str, str)            # (sid, 实时译文)
    final_zh = QtCore.Signal(str, str)           # (sid, 最终译文)
    level = QtCore.Signal(float)
    running_changed = QtCore.Signal(bool)
    downloading_changed = QtCore.Signal(bool)    # 正在下载识别模型
    state_changed = QtCore.Signal(dict)          # 诊断 / 首次配置面板状态
    download_progress = QtCore.Signal(float, str)

    def __init__(self, parent=None):
        super().__init__(parent)
        self.pipe = None
        self.running = False
        self._dl = None
        self._stopping = None
        self._was_cancelled = False
        self.state: dict = {
            "running": False,
            "downloading": False,
            "status": "尚未开始",
            "error": "",
            "audio": "未检查",
            "asr": "未启动",
            "translate": "未检查",
            "model": "未检查",
            "queue": {"pending": 0, "oldest_s": 0, "failed": 0},
            "progress": 0.0,
            "last_ok": 0.0,
            "last_error": "",
        }

    def available(self) -> tuple[bool, str]:
        from .paths import MODELS
        if not (MODELS / "parakeet-ja-0.6b-int8").exists() or not (MODELS / "silero_vad.onnx").exists():
            from .download import missing
            if missing():
                return False, "缺少识别模型（约 630MB）"
        return True, ""

    @property
    def downloading(self) -> bool:
        return bool(self._dl and self._dl.running)

    # ---------- 状态 ----------
    def _set_state(self, **kw):
        self.state.update(kw)
        self.state_changed.emit(dict(self.state))

    def diagnostics(self) -> dict:
        return dict(self.state, model_ready=self.available()[0], downloading=self.downloading)

    def preflight(self) -> dict:
        """首次使用前检查：声音设备、模型、磁盘、翻译接口。不启动任何线程。"""
        from .paths import MODELS
        from .download import FILES, missing
        from .audio import list_devices
        checks = {}
        src = str(cfg.get("live.audio.source", "loopback") or "loopback")
        dev_name = str(cfg.get("live.audio.device", "") or "")
        try:
            devs = list_devices()
        except Exception as e:  # noqa: BLE001
            devs = {"loopback": [], "mic": []}
            dev_err = str(e)
        else:
            dev_err = ""
        pool = devs.get(src) or []
        chosen = dev_name if dev_name in pool else (pool[0] if pool else "")
        if dev_err:
            checks["audio"] = ("error", f"声音设备检查失败：{dev_err}")
        elif not pool:
            kind = "系统声音" if src == "loopback" else "麦克风"
            checks["audio"] = ("error", f"没有可用的{kind}设备，请检查音频输出/输入设备")
        else:
            checks["audio"] = ("ok", f"{'系统声音' if src == 'loopback' else '麦克风'}：{chosen or '默认设备'}")

        miss = missing()
        if not miss:
            checks["model"] = ("ok", "识别模型已就绪")
        else:
            need_mb = sum(f[3] for f in miss) / 1e6
            checks["model"] = ("warn", f"缺少识别模型，需要下载约 {need_mb:.0f} MB")

        try:
            base = MODELS if MODELS.exists() else ROOT
            # 向上找存在的目录再取磁盘空间
            probe = base
            while not probe.exists() and probe.parent != probe:
                probe = probe.parent
            free_mb = shutil.disk_usage(str(probe)).free / 1e6
            need_mb = sum(f[3] for f in miss) / 1e6
            if free_mb < need_mb + 100:
                checks["disk"] = ("error", f"磁盘剩余 {free_mb:.0f} MB，不足以存放模型（至少需要 {need_mb + 100:.0f} MB）")
            else:
                checks["disk"] = ("ok", f"磁盘剩余 {free_mb:.0f} MB")
        except Exception as e:  # noqa: BLE001
            checks["disk"] = ("warn", f"无法读取磁盘空间：{e}")

        want_tr = bool(cfg.get("live.translate.enabled", True))
        if not want_tr:
            checks["translate"] = ("ok", "翻译已关闭（仅识别）")
        elif _api_key():
            checks["translate"] = ("ok", "翻译接口已配置 API Key")
        else:
            checks["translate"] = ("warn", "未配置翻译 API Key：可以识别日语，但不会显示中文译文")

        values = {k: v[0] for k, v in checks.items()}
        fatal = any(values.get(k) == "error" for k in ("audio", "disk"))
        overall = "error" if fatal else ("need_download" if miss else "ready")
        self._set_state(
            model=checks["model"][1],
            audio=checks["audio"][1],
            translate=checks["translate"][1],
            status={"error": "环境检查未通过", "need_download": "需要下载模型", "ready": "环境就绪"}.get(overall, overall),
            error="" if not fatal else checks["audio"][1] if values.get("audio") == "error" else checks["disk"][1],
        )
        return {"overall": overall, "checks": checks}

    # ---------- 控制 ----------
    def toggle(self):
        if self.downloading:
            self._dl.cancel()
        elif self.running:
            self.stop()
        else:
            self.start_listen()

    def start_listen(self):
        if self.running or self.downloading:
            return
        if self._stopping is not None:
            # 上一轮音频线程还在收尾：稍后重试，避免重复打开采集设备
            QtCore.QTimer.singleShot(150, self.start_listen)
            return
        pre = self.preflight()
        if pre["overall"] == "error":
            self.error.emit(self.state.get("error") or "环境检查未通过")
            return
        if not self.available()[0]:
            self._download()
            return
        from .pipeline import Pipeline       # 重依赖（numpy / sherpa-onnx）用到时才导入
        p = Pipeline(_LiveConfig())
        p.sig_status.connect(self._on_status)
        p.sig_error.connect(self._on_error)
        p.sig_partial.connect(self.partial)
        p.sig_segment.connect(lambda seg: self.segment.emit(seg.sid, seg.jp))
        p.sig_live_zh.connect(self.live_zh)
        p.sig_final_zh.connect(self.final_zh)
        p.sig_level.connect(self.level)
        p.sig_translate_queue.connect(self._on_queue)
        p.sig_translate_failed.connect(lambda sid, err: self._set_state(translate=f"翻译失败：{err}"[:120]))
        p.sig_translate_info.connect(lambda info: self._set_state(translate="翻译正常", last_ok=__import__("time").time()))
        p.finished.connect(lambda p=p: self._finished() if self.pipe is p else None)
        self.pipe = p
        self.running = True
        self._set_state(running=True, asr="加载模型/打开音频中…", status="正在启动实时字幕…", error="")
        p.start()
        self.running_changed.emit(True)

    def _on_status(self, text: str):
        asr = self.state.get("asr") or ""
        if "加载" in text or "模型" in text:
            asr = text
        elif "聆听" in text:
            asr = "识别中"
            netstate.mark("live.asr", netstate.OK)
        elif "打开音频" in text:
            self._set_state(audio=text)
        self._set_state(status=text, asr=asr)
        self.status.emit(text)

    def _on_error(self, msg: str):
        self._set_state(error=msg, last_error=msg, status="出错：" + msg)
        self.error.emit(msg)

    def _on_queue(self, info: dict):
        q = dict(info or {})
        tr = self.state.get("translate") or "等待翻译"
        if q.get("failed"):
            tr = f"翻译失败 {q['failed']} 条"
        elif q.get("pending"):
            tr = f"翻译排队 {q['pending']} 条"
        elif self.running:
            tr = "翻译正常"
        self._set_state(queue=q, translate=tr)

    def _download(self):
        """第一次使用：在后台下载模型，下完自动开始聆听。"""
        from .download import ModelDownloader
        if self._dl is None:
            self._dl = ModelDownloader(self)
            self._dl.progress.connect(self._on_dl_progress)
            self._dl.finished.connect(self._downloaded)
        self._was_cancelled = False
        self._set_state(downloading=True, status="正在连接下载服务器…", error="", progress=0.0)
        self.status.emit("正在连接下载服务器…")
        self._dl.start()
        self.downloading_changed.emit(True)

    def _on_dl_progress(self, frac: float, text: str):
        self._set_state(downloading=True, progress=float(frac), status=text)
        self.download_progress.emit(float(frac), text)
        self.status.emit(text)
        if frac <= 0.01:
            netstate.mark("live.download", netstate.LOADING, detail=text)
        else:
            netstate.mark("live.download", netstate.LOADING, detail=text)

    def _downloaded(self, ok: bool, msg: str):
        self._set_state(downloading=False)
        self.downloading_changed.emit(False)
        if ok:
            netstate.mark("live.download", netstate.OK)
            self._set_state(status="模型下载完成", progress=1.0, error="")
            self.status.emit("模型下载完成")
            self.start_listen()
        elif msg == "已取消" or self._was_cancelled:
            netstate.mark("live.download", netstate.IDLE, "已取消")
            self._set_state(status="已取消下载", error="")
            self.status.emit("已取消下载")
        else:
            netstate.mark("live.download", netstate.classify(msg), msg)
            self._set_state(status="模型下载失败", error=msg, last_error=msg)
            self.error.emit(msg)

    def cancel_download(self):
        if self._dl and self._dl.running:
            self._was_cancelled = True
            self._dl.cancel()
            self._set_state(status="正在取消下载…")

    def retry_download(self):
        if not self.downloading:
            self._download()

    def clip(self, sid: str):
        for pipe in (self.pipe, getattr(self, "_last_pipe", None)):
            if pipe is not None and sid:
                try:
                    a = pipe.get_clip(sid)
                    if a is not None:
                        return a
                except Exception:  # noqa: BLE001
                    pass
        return None

    def stop(self, wait: bool = False):
        """停止聆听。等待音频线程结束放到后台，不阻塞界面（退出程序时 wait=True）。"""
        p, self.pipe = self.pipe, None
        if p is not None:
            self._last_pipe = p
        self._finished()
        if p is None:
            return
        if wait:
            try:
                p.stop()
            except Exception:  # noqa: BLE001
                pass
            self._set_state(status="已停止", asr="已停止")
            return
        from ..core.bg import run_bg
        self._stopping = p                     # 保持引用直到线程结束
        self._set_state(status="正在停止…", asr="正在释放音频/模型资源…")

        def done(_r=None):
            self._stopping = None
            self._set_state(asr="已停止", status="已停止")

        run_bg(lambda: p.stop(), on_done=done)

    def _finished(self):
        if self.running:
            self.running = False
            self.running_changed.emit(False)
        self.pipe = None
        self._set_state(running=False, queue={"pending": 0, "oldest_s": 0, "failed": 0})

    def shutdown(self):
        """应用退出：取消模型下载并等待音频线程结束，避免残留线程。"""
        if self.downloading and self._dl is not None:
            self._was_cancelled = True
            self._dl.cancel()
        self.stop(wait=True)

    def start(self):
        pass