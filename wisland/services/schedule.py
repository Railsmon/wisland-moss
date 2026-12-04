# -*- coding: utf-8 -*-
"""日程服务：本地 JSON 持久化，支持增删改、提前提醒与 .ics 导入。"""
from __future__ import annotations

import json
import os
import re
import time
import uuid
from datetime import datetime, timedelta

from PySide6 import QtCore

from ..core.config import DATA_DIR, cfg

SCHEDULE_PATH = DATA_DIR / "schedule.json"


def _iso(dt: datetime) -> str:
    return dt.strftime("%Y-%m-%d %H:%M")


def _parse_iso(s: str) -> datetime | None:
    s = (s or "").strip()
    if not s:
        return None
    for fmt in ("%Y-%m-%d %H:%M", "%Y-%m-%d %H:%M:%S", "%Y-%m-%dT%H:%M:%S", "%Y-%m-%d"):
        try:
            return datetime.strptime(s, fmt)
        except ValueError:
            continue
    return None


def _ics_dt(s: str) -> datetime | None:
    """解析 iCalendar 里的日期时间（含 Z 后缀与基本格式）。"""
    s = (s or "").strip()
    if not s:
        return None
    s = s.rstrip("Z")
    for fmt in ("%Y%m%dT%H%M%S", "%Y%m%dT%H%M", "%Y%m%d"):
        try:
            return datetime.strptime(s, fmt)
        except ValueError:
            continue
    return None


class ScheduleService(QtCore.QObject):
    changed = QtCore.Signal(list)       # 全部事件
    reminder = QtCore.Signal(dict)      # {title, sub}

    def __init__(self, parent=None):
        super().__init__(parent)
        self._events: list[dict] = []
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
            self._events = json.loads(SCHEDULE_PATH.read_text(encoding="utf-8"))
        except Exception:  # noqa: BLE001
            self._events = []
        for ev in self._events:
            ev.setdefault("all_day", False)
            ev.setdefault("note", "")

    def _save(self):
        try:
            tmp = SCHEDULE_PATH.with_suffix(".tmp")
            tmp.write_text(json.dumps(self._events, ensure_ascii=False, indent=2), encoding="utf-8")
            os.replace(tmp, SCHEDULE_PATH)
        except Exception:  # noqa: BLE001
            pass

    # ---------------- 查询 ----------------
    def events(self) -> list[dict]:
        return sorted(self._events, key=lambda e: e.get("start", ""))

    def upcoming(self, limit: int = 50) -> list[dict]:
        now = datetime.now()
        out = []
        for ev in self._events:
            st = _parse_iso(ev.get("start"))
            if st is None:
                continue
            end = _parse_iso(ev.get("end")) if ev.get("end") else st + timedelta(hours=1)
            if end < now:
                continue
            out.append(ev)
        out.sort(key=lambda e: e.get("start", ""))
        return out[:limit]

    # ---------------- 增删改 ----------------
    def add(self, title: str, start: str, end: str = "", note: str = "", all_day: bool = False) -> dict:
        title = (title or "").strip()
        if not title or not start:
            return {}
        ev = {"id": uuid.uuid4().hex, "title": title, "start": start.strip(),
              "end": (end or "").strip(), "note": (note or "").strip(), "all_day": bool(all_day)}
        self._events.append(ev)
        self._save()
        self._emit()
        return ev

    def update(self, event_id: str, **fields):
        for ev in self._events:
            if ev.get("id") == event_id:
                ev.update(fields)
                self._alerted.discard(event_id)
                self._save()
                self._emit()
                return

    def remove(self, event_id: str):
        self._events = [e for e in self._events if e.get("id") != event_id]
        self._alerted.discard(event_id)
        self._save()
        self._emit()

    # ---------------- .ics 导入 ----------------
    def import_ics(self, path: str) -> int:
        try:
            text = open(path, encoding="utf-8", errors="ignore").read()
        except OSError:
            return 0
        added = 0
        for block in re.findall(r"BEGIN:VEVENT(.*?)END:VEVENT", text, re.S | re.I):
            title = re.search(r"(?:^|\n)SUMMARY(?:;[^:]*)?:([^\n]*)", block, re.I)
            start = re.search(r"(?:^|\n)DTSTART(?:;[^:]*)?:([^\n]*)", block, re.I)
            end = re.search(r"(?:^|\n)DTEND(?:;[^:]*)?:([^\n]*)", block, re.I)
            t = (title.group(1) or "日程").strip().rstrip("\r")
            s = _ics_dt((start.group(1) or "").strip()) if start else None
            if s is None:
                continue
            e = _ics_dt((end.group(1) or "").strip()) if end else s + timedelta(hours=1)
            self._events.append({
                "id": uuid.uuid4().hex, "title": t,
                "start": _iso(s), "end": _iso(e), "note": "", "all_day": False,
            })
            added += 1
        if added:
            self._save()
            self._emit()
        return added

    # ---------------- 提醒 ----------------
    def _tick(self):
        if not cfg.get("schedule.reminder", True):
            return
        lead = max(0, int(cfg.get("schedule.lead_min") or 10)) * 60
        now = time.time()
        for ev in self._events:
            st = _parse_iso(ev.get("start"))
            if st is None or ev.get("id") in self._alerted:
                continue
            ts = st.timestamp()
            if now >= ts - lead and now < ts + 60:
                self._alerted.add(ev.get("id"))
                mins = max(0, int((ts - now) // 60))
                self.reminder.emit({
                    "title": "日程提醒",
                    "sub": ev.get("title", "") + f" · {st.strftime('%H:%M')}" + (f"（{mins} 分钟后）" if mins > 0 else "（现在）"),
                })

    def _emit(self):
        self.changed.emit(self.events())
