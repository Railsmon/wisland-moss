# -*- coding: utf-8 -*-
"""待办事项服务：本地 JSON 持久化，支持完成 / 置顶 / 删除 / 到期提醒。"""
from __future__ import annotations

import json
import os
import time
import uuid
from datetime import datetime

from PySide6 import QtCore

from ..core.config import DATA_DIR, cfg

TODO_PATH = DATA_DIR / "todos.json"


def _now_iso() -> str:
    return datetime.now().strftime("%Y-%m-%d %H:%M")


def _parse_due(s: str) -> float | None:
    """把到期时间字符串解析成时间戳，失败返回 None。"""
    s = (s or "").strip()
    if not s:
        return None
    for fmt in ("%Y-%m-%d %H:%M", "%Y-%m-%d %H:%M:%S", "%Y-%m-%d"):
        try:
            return datetime.strptime(s, fmt).timestamp()
        except ValueError:
            continue
    return None


class TodoService(QtCore.QObject):
    changed = QtCore.Signal(list)       # 全部待办（含已完成）
    reminder = QtCore.Signal(dict)      # {title, sub}

    def __init__(self, parent=None):
        super().__init__(parent)
        self._items: list[dict] = []
        self._load()
        self._timer = QtCore.QTimer(self, interval=30_000, timeout=self._tick)
        self._alerted: set[str] = set()

    def start(self):
        self._timer.start()
        self._emit()

    def stop(self):
        self._timer.stop()

    # ---------------- 持久化 ----------------
    def _load(self):
        try:
            self._items = json.loads(TODO_PATH.read_text(encoding="utf-8"))
        except Exception:  # noqa: BLE001
            self._items = []
        for it in self._items:
            it.setdefault("pinned", False)
            it.setdefault("done", False)

    def _save(self):
        try:
            tmp = TODO_PATH.with_suffix(".tmp")
            tmp.write_text(json.dumps(self._items, ensure_ascii=False, indent=2), encoding="utf-8")
            os.replace(tmp, TODO_PATH)
        except Exception:  # noqa: BLE001
            pass

    # ---------------- 操作 ----------------
    def items(self, include_done: bool = True) -> list[dict]:
        if include_done:
            return list(self._items)
        return [it for it in self._items if not it.get("done")]

    def add(self, text: str, due: str = "") -> dict:
        text = (text or "").strip()
        if not text:
            return {}
        it = {"id": uuid.uuid4().hex, "text": text, "done": False, "pinned": False,
              "due": due.strip(), "created": _now_iso()}
        self._items.append(it)
        self._save()
        self._emit()
        return it

    def set_done(self, item_id: str, done: bool = True):
        for it in self._items:
            if it.get("id") == item_id:
                was = bool(it.get("done"))
                it["done"] = bool(done)
                if it["done"]:
                    self._alerted.discard(item_id)
                if was != it["done"]:
                    self._save()
                    self._emit()
                return

    def toggle(self, item_id: str):
        for it in self._items:
            if it.get("id") == item_id:
                it["done"] = not bool(it.get("done"))
                if it["done"]:
                    self._alerted.discard(item_id)
                self._save()
                self._emit()
                return

    def remove(self, item_id: str):
        self._items = [it for it in self._items if it.get("id") != item_id]
        self._alerted.discard(item_id)
        self._save()
        self._emit()

    def pin(self, item_id: str):
        for it in self._items:
            if it.get("id") == item_id:
                it["pinned"] = not bool(it.get("pinned"))
                self._save()
                self._emit()
                return

    def set_due(self, item_id: str, due: str):
        for it in self._items:
            if it.get("id") == item_id:
                it["due"] = (due or "").strip()
                self._alerted.discard(item_id)
                self._save()
                self._emit()
                return

    def clear_done(self):
        self._items = [it for it in self._items if not it.get("done")]
        self._save()
        self._emit()

    # ---------------- 提醒 ----------------
    def _tick(self):
        if not cfg.get("todo.reminder", True):
            return
        lead = max(0, int(cfg.get("todo.lead_min") or 10)) * 60
        now = time.time()
        for it in self._items:
            if it.get("done"):
                continue
            due = _parse_due(it.get("due"))
            if due is None:
                continue
            if now >= due - lead and it.get("id") not in self._alerted:
                self._alerted.add(it.get("id"))
                mins = max(0, int((due - now) // 60))
                self.reminder.emit({
                    "title": "待办即将到期",
                    "sub": it.get("text", "") + (f"（{mins} 分钟后）" if mins > 0 else "（已到期）"),
                })

    def _emit(self):
        self.changed.emit(self._items)
