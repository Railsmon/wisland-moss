# -*- coding: utf-8 -*-
"""专注番茄钟与健康提醒（喝水 / 久坐）服务。"""
from __future__ import annotations

import json
import os
import sys
import time
from datetime import datetime

from PySide6 import QtCore

from ..core.config import DATA_DIR, cfg

HEALTH_PATH = DATA_DIR / "health.json"


def _parse_hhmm(s: str, default_min: int) -> int:
    try:
        h, m = str(s).strip().split(":", 1)
        return max(0, min(23, int(h))) * 60 + max(0, min(59, int(m)))
    except Exception:  # noqa: BLE001
        return default_min


def _beep():
    if sys.platform != "win32" or not cfg.get("focus.sound", True):
        return
    try:
        import winsound
        winsound.MessageBeep(winsound.MB_OK)
    except Exception:  # noqa: BLE001
        pass


class FocusService(QtCore.QObject):
    """番茄钟状态机 + 喝水 / 久坐定时提醒（支持时段与午休免打扰，专注中自动延后健康提醒）。"""
    changed = QtCore.Signal(dict)
    pomodoro_alert = QtCore.Signal(dict)   # {phase: 'focus'|'break', title, sub}
    health_alert = QtCore.Signal(dict)     # {kind: 'water'|'sit', title, sub}

    def __init__(self, parent=None):
        super().__init__(parent)
        self.phase = "idle"         # idle | focus | break
        self.running = False
        self.remaining_s = self._focus_secs()
        self.total_s = self.remaining_s
        self.today = time.strftime("%Y-%m-%d")
        self.water_ml = 0
        self.pomodoros = 0
        self.sit_seconds = 0
        self._last_water_ts = time.monotonic()
        self._last_sit_ts = time.monotonic()
        self._sit_snooze_until = 0.0
        self._deferred_water = False
        self._deferred_sit = False
        self._load_daily()

        self._pomo_timer = QtCore.QTimer(self, interval=1000, timeout=self._on_pomo_tick)
        self._health_timer = QtCore.QTimer(self, interval=15_000, timeout=self._on_health_tick)

    def start(self):
        now = time.monotonic()
        self._last_water_ts = now
        self._last_sit_ts = now
        self._health_timer.start()
        self._emit()

    def stop(self):
        self._pomo_timer.stop()
        self._health_timer.stop()
        self._save_daily()

    # ---------------- 配置辅助 ----------------
    @staticmethod
    def _focus_secs() -> int:
        return max(1, int(cfg.get("focus.focus_min") or 25)) * 60

    @staticmethod
    def _break_secs() -> int:
        return max(1, int(cfg.get("focus.break_min") or 5)) * 60

    def reload_durations(self):
        if self.phase == "idle" and not self.running:
            self.remaining_s = self._focus_secs()
            self.total_s = self.remaining_s
            self._emit()

    # ---------------- 每日持久化 ----------------
    def _rollover_if_needed(self):
        cur = time.strftime("%Y-%m-%d")
        if cur != self.today:
            self.today = cur
            self.water_ml = 0
            self.pomodoros = 0
            self._save_daily()

    def _load_daily(self):
        try:
            d = json.loads(HEALTH_PATH.read_text(encoding="utf-8"))
            if d.get("date") == self.today:
                self.water_ml = int(d.get("water_ml") or 0)
                self.pomodoros = int(d.get("pomodoros") or 0)
        except Exception:  # noqa: BLE001
            pass

    def _save_daily(self):
        try:
            tmp = HEALTH_PATH.with_suffix(".tmp")
            tmp.write_text(
                json.dumps({"date": self.today, "water_ml": self.water_ml, "pomodoros": self.pomodoros},
                           ensure_ascii=False),
                encoding="utf-8",
            )
            os.replace(tmp, HEALTH_PATH)
        except Exception:  # noqa: BLE001
            pass

    # ---------------- 番茄钟控制 ----------------
    def start_focus(self):
        self.phase = "focus"
        self.total_s = self._focus_secs()
        self.remaining_s = self.total_s
        self.running = True
        self._pomo_timer.start()
        self._emit()

    def start_break(self):
        self.phase = "break"
        self.total_s = self._break_secs()
        self.remaining_s = self.total_s
        self.running = True
        self._pomo_timer.start()
        self._emit()

    def toggle_pomodoro(self):
        if self.running:
            self.running = False
            self._pomo_timer.stop()
            self._emit()
            return
        if self.phase == "idle":
            self.start_focus()
        else:
            self.running = True
            self._pomo_timer.start()
            self._emit()

    def reset_pomodoro(self):
        self._pomo_timer.stop()
        self.running = False
        self.phase = "idle"
        self.total_s = self._focus_secs()
        self.remaining_s = self.total_s
        self._emit()

    def skip_phase(self):
        if self.phase == "focus":
            self.start_break()
        else:
            self.start_focus()

    def _on_pomo_tick(self):
        if not self.running:
            return
        self.remaining_s = max(0, self.remaining_s - 1)
        if self.remaining_s > 0:
            self._emit()
            return
        finished = self.phase
        self._rollover_if_needed()
        _beep()
        if finished == "focus":
            self.pomodoros += 1
            self._save_daily()
            self.start_break()
            self.pomodoro_alert.emit({
                "phase": "focus",
                "title": "番茄专注完成",
                "sub": f"休息 {int(cfg.get('focus.break_min') or 5)} 分钟",
            })
            self._flush_deferred_health()
        else:
            self.reset_pomodoro()
            self.pomodoro_alert.emit({
                "phase": "break",
                "title": "休息结束",
                "sub": "可以开始下一轮专注",
            })

    # ---------------- 健康提醒 ----------------
    def _in_quiet_time(self, now_dt: datetime | None = None) -> bool:
        dt = now_dt or datetime.now()
        cur_m = dt.hour * 60 + dt.minute
        sh_v = cfg.get("health.start_hour")
        eh_v = cfg.get("health.end_hour")
        sh = int(9 if sh_v is None else sh_v) * 60
        eh = int(22 if eh_v is None else eh_v) * 60
        if sh <= eh:
            if not (sh <= cur_m < eh):
                return True
        else:
            if eh <= cur_m < sh:
                return True
        if cfg.get("health.lunch_quiet", True):
            ls = _parse_hhmm(cfg.get("health.lunch_start", "12:00"), 12 * 60)
            le = _parse_hhmm(cfg.get("health.lunch_end", "13:30"), 13 * 60 + 30)
            if ls <= cur_m < le:
                return True
        return False

    def _flush_deferred_health(self):
        if self._in_quiet_time():
            self._deferred_water = self._deferred_sit = False
            return
        if self._deferred_water:
            self._deferred_water = False
            self._fire_water_alert()
        if self._deferred_sit:
            self._deferred_sit = False
            self._fire_sit_alert()

    def _fire_water_alert(self):
        _beep()
        cup = int(cfg.get("health.water_cup_ml") or 250)
        goal = int(cfg.get("health.water_goal_ml") or 2000)
        self._last_water_ts = time.monotonic()
        self.health_alert.emit({
            "kind": "water",
            "title": "该喝水啦",
            "sub": f"今日 {self.water_ml}/{goal} ml · +{cup}ml",
        })

    def _fire_sit_alert(self):
        _beep()
        mins = int(cfg.get("health.sit_interval_min") or 60)
        self._last_sit_ts = time.monotonic()
        self.health_alert.emit({
            "kind": "sit",
            "title": "久坐提醒",
            "sub": f"已连续坐 {mins} 分钟，起身活动一下",
        })

    def _on_health_tick(self):
        self._rollover_if_needed()
        now = time.monotonic()
        self.sit_seconds = max(0, int(now - self._last_sit_ts))
        if self._in_quiet_time():
            self._emit()
            return
        focusing = self.running and self.phase == "focus"
        if cfg.get("health.water_enabled", True):
            goal = int(cfg.get("health.water_goal_ml") or 2000)
            w_iv_v = cfg.get("health.water_interval_min")
            iv_s = max(1, int(45 if w_iv_v is None else w_iv_v)) * 60
            if self.water_ml < goal and (now - self._last_water_ts) >= iv_s:
                if focusing:
                    self._deferred_water = True
                else:
                    self._fire_water_alert()
        if cfg.get("health.sit_enabled", True) and now >= self._sit_snooze_until:
            s_iv_v = cfg.get("health.sit_interval_min")
            iv_s = max(1, int(60 if s_iv_v is None else s_iv_v)) * 60
            if (now - self._last_sit_ts) >= iv_s:
                if focusing:
                    self._deferred_sit = True
                else:
                    self._fire_sit_alert()
        self._emit()

    def drink_water(self, ml: int | None = None):
        self._rollover_if_needed()
        cup = int(ml or cfg.get("health.water_cup_ml") or 250)
        self.water_ml += max(10, cup)
        self._last_water_ts = time.monotonic()
        self._deferred_water = False
        self._save_daily()
        self._emit()

    def stand_up(self):
        self._last_sit_ts = time.monotonic()
        self.sit_seconds = 0
        self._sit_snooze_until = 0.0
        self._deferred_sit = False
        self._emit()

    def snooze_sit(self, minutes: int = 10):
        self._sit_snooze_until = time.monotonic() + max(1, minutes) * 60
        self._deferred_sit = False
        self._emit()

    def snapshot(self) -> dict:
        now = time.monotonic()
        w_iv = max(5, int(cfg.get("health.water_interval_min") or 45)) * 60
        s_iv = max(10, int(cfg.get("health.sit_interval_min") or 60)) * 60
        return {
            "phase": self.phase,
            "running": self.running,
            "remaining_s": self.remaining_s,
            "total_s": max(1, self.total_s),
            "pomodoros": self.pomodoros,
            "water_ml": self.water_ml,
            "water_goal": int(cfg.get("health.water_goal_ml") or 2000),
            "water_cup": int(cfg.get("health.water_cup_ml") or 250),
            "water_next_s": max(0, int(w_iv - (now - self._last_water_ts))),
            "sit_s": max(0, int(now - self._last_sit_ts)),
            "sit_goal_s": s_iv,
        }

    def _emit(self):
        self.changed.emit(self.snapshot())
