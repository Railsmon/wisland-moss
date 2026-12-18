# -*- coding: utf-8 -*-
"""统一网络请求状态登记：让页面和诊断页能区分“没请求 / 加载中 / 成功 / 网络异常 / 服务异常 / 超时 / 配置错误 / 过期”。"""
from __future__ import annotations

import threading
import time

IDLE = "idle"
LOADING = "loading"
OK = "ok"
NETWORK = "network"
SERVICE = "service"
TIMEOUT = "timeout"
STALE = "stale"
CONFIG = "config"

LABELS = {
    IDLE: "尚未请求",
    LOADING: "请求中…",
    OK: "正常",
    NETWORK: "网络异常",
    SERVICE: "服务异常",
    TIMEOUT: "请求超时",
    STALE: "数据已过期",
    CONFIG: "配置错误",
}

_LOCK = threading.RLock()
_STATES: dict[str, dict] = {}


def classify(exc: Exception | str, *, config_hint: str = "") -> str:
    """把常见异常归类到统一状态。"""
    msg = str(exc or "")
    low = msg.lower()
    if config_hint and config_hint in msg:
        return CONFIG
    if "api key" in low or "未设置" in msg or "模型名不对" in msg or "配置" in msg:
        return CONFIG
    if "超时" in msg or "timeout" in low or "timed out" in low:
        return TIMEOUT
    if any(k in low for k in ("cannot connect", "connection", "无法连接", "网络", "getaddrinfo", "nameresolution", "ssl", "proxy")):
        return NETWORK
    if any(k in msg for k in ("HTTP", "服务", "余额", "无权限", "繁忙", "server")):
        return SERVICE
    return NETWORK


def mark(key: str, state: str, error: str = "", *, detail: str = "") -> dict:
    now = time.time()
    with _LOCK:
        cur = _STATES.setdefault(key, {"key": key, "state": IDLE, "error": "",
                                       "last_ok": 0.0, "last_try": 0.0, "detail": ""})
        cur["state"] = state
        cur["last_try"] = now
        cur["error"] = "" if state == OK else str(error or "")[:200]
        if state == OK:
            cur["last_ok"] = now
        if detail:
            cur["detail"] = detail
        return dict(cur)


def get(key: str) -> dict:
    with _LOCK:
        cur = _STATES.get(key)
        return dict(cur) if cur else {"key": key, "state": IDLE, "error": "", "last_ok": 0.0,
                                      "last_try": 0.0, "detail": ""}


def snapshot() -> dict[str, dict]:
    with _LOCK:
        return {k: dict(v) for k, v in _STATES.items()}


def reset(key: str | None = None):
    with _LOCK:
        if key is None:
            _STATES.clear()
        else:
            _STATES.pop(key, None)


def label(state: str) -> str:
    return LABELS.get(state, state)