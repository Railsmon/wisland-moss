"""账户用量页。每个数据源独立刷新，网络查询均在后台运行。"""
from __future__ import annotations

import json
import time
import urllib.request

from PySide6 import QtCore, QtWidgets

from ...core.bg import run_bg
from ...core.config import cfg
from ...services.usage import codex_limits, latest_session_tokens, token_totals
from ..theme import G, W, theme, ui_font
from ..widgets import Card, IconButton, Label, ScrollArea, hbox, vbox
from .base import Page


def _probe_custom_provider(pv: dict) -> str:
    url = str(pv.get("url") or "").strip().rstrip("/")
    key = str(pv.get("key") or "").strip()
    if not url or not key:
        return "未配置地址或 Key"
    headers = {"Authorization": f"Bearer {key}", "User-Agent": "wisland-moss/0.1.0"}
    # 1) 尝试常见余额接口（DeepSeek / OneAPI / NewAPI 等）
    for ep in ("/user/balance", "/dashboard/billing/credit_grants"):
        try:
            req = urllib.request.Request(f"{url}{ep}", headers=headers)
            with urllib.request.urlopen(req, timeout=6) as r:
                d = json.loads(r.read().decode("utf-8", "replace"))
            infos = d.get("balance_infos")
            if isinstance(infos, list) and infos:
                bal = float(infos[0].get("total_balance", 0))
                cur = infos[0].get("currency", "CNY")
                warn = " ⚠低于预警" if (cfg.get("usage.low_alert", True) and bal <= float(cfg.get("usage.alert_threshold") or 10)) else ""
                return f"余额：{bal:.2f} {cur}{warn}"
            if "total_available" in d:
                bal = float(d["total_available"])
                warn = " ⚠低于预警" if (cfg.get("usage.low_alert", True) and bal <= float(cfg.get("usage.alert_threshold") or 10)) else ""
                return f"可用额度：{bal:.2f}{warn}"
        except Exception:  # noqa: BLE001
            pass
    # 2) 回退到 /models 或 Gemini /v1beta/models 连通性检查
    try:
        if "generativelanguage.googleapis.com" in url:
            req = urllib.request.Request(f"{url}/v1beta/models?key={key}", headers={"User-Agent": "wisland-moss/0.1.0"})
        else:
            req = urllib.request.Request(f"{url}/models", headers=headers)
        with urllib.request.urlopen(req, timeout=6) as r:
            return f"接口正常（HTTP {r.status}）"
    except Exception as e:  # noqa: BLE001
        return f"查询失败：{e}"


class UsagePage(Page):
    key, glyph, title, height = "usage", G.PULSE, "用量", 330

    def __init__(self, ctx):
        super().__init__(ctx)
        self.pending = 0
        self.updated = 0.0
        self.refresh_btn = IconButton(G.REFRESH, 28, 12, "刷新用量")
        self.refresh_btn.clicked.connect(self.refresh)
        self.status = Label("", 11, level=3)
        self.fields: dict[str, QtWidgets.QLabel] = {}
        self._scroll = ScrollArea()
        self._scroll_lay = vbox(None)
        self._scroll.inner.setLayout(self._scroll_lay)
        self.rebuild_cards()
        self.setLayout(vbox(hbox(None, self.status, self.refresh_btn), (self._scroll, 1)))
        theme.changed.connect(self._style)
        self._style()

    def rebuild_cards(self):
        while self._scroll_lay.count():
            it = self._scroll_lay.takeAt(0)
            if it.widget():
                it.widget().deleteLater()
        self.fields.clear()

        specs: list[tuple[str, tuple[str, ...]]] = []
        if cfg.get("usage.show_deepseek", True):
            specs.append(("DeepSeek", ("tokens", "balance")))
        if cfg.get("usage.show_codex", True):
            specs.append(("Codex", ("session", "limits")))
        for i, pv in enumerate(cfg.get("usage.providers") or []):
            name = str(pv.get("name") or f"模型 {i + 1}")
            specs.append((name, (f"custom_{i}",)))

        for provider, keys in specs:
            card = Card(radius=14)
            labels = []
            for key in keys:
                label = QtWidgets.QLabel("读取中…")
                label.setTextFormat(QtCore.Qt.TextFormat.PlainText)
                label.setWordWrap(True)
                label.setFont(ui_font(13))
                self.fields[key] = label
                labels.append(label)
            card.setLayout(vbox(Label(provider, 15, W.DemiBold), *labels, spacing=5, margins=(14, 10, 14, 10)))
            self._scroll_lay.addWidget(card)
        self._scroll_lay.addStretch(1)
        self._style()

    def _style(self):
        for label in self.fields.values():
            label.setStyleSheet(f"background:transparent;color:{theme.qss_color(theme.text2())}")

    def on_show(self):
        super().on_show()
        if not self.updated or time.monotonic() - self.updated > 60:
            self.refresh()

    def refresh(self):
        if self.pending:
            return

        def tokens():
            inputs, outputs = token_totals()
            return f"Wisland 已记录 {inputs + outputs:,} tokens · 输入 {inputs:,} · 输出 {outputs:,}"

        def session():
            count = latest_session_tokens()
            return "最近本机会话暂无 token 记录" if count is None else f"最近本机会话累计 {count:,} tokens"

        jobs: dict[str, object] = {}
        if "tokens" in self.fields:
            jobs["tokens"] = tokens
        if "balance" in self.fields:
            jobs["balance"] = self.ctx.translate.balance
        if "session" in self.fields:
            jobs["session"] = session
        if "limits" in self.fields:
            jobs["limits"] = codex_limits
        for i, pv in enumerate(cfg.get("usage.providers") or []):
            k = f"custom_{i}"
            if k in self.fields:
                jobs[k] = lambda p=dict(pv): _probe_custom_provider(p)

        self.pending = len(jobs)
        self.refresh_btn.setEnabled(False)
        self.status.setText("正在刷新…")
        for key, fn in jobs.items():
            run_bg(fn, on_done=lambda value, k=key: self._done(k, value),
                   on_error=lambda exc, k=key: self._error(k, exc))

    def _error(self, key, exc):
        from ...core import net as _net
        if isinstance(exc, _net.HTTPStatusError):
            code = exc.status_code
            message = "请检查 DeepSeek API Key" if code == 401 else f"余额查询失败（HTTP {code}）"
        elif key == "limits" and isinstance(exc, RuntimeError):
            message = str(exc)
        else:
            message = {
                "tokens": "本地用量记录读取失败",
                "session": "本机会话记录读取失败",
                "limits": "无法读取 Codex 额度，请检查 CLI 和登录状态",
                "balance": "无法读取余额，请检查网络后刷新",
            }.get(key, f"查询失败：{exc}")
        self._done(key, message)

    def _done(self, key, value):
        if key in self.fields:
            self.fields[key].setText(value)
        self.pending = max(0, self.pending - 1)
        if not self.pending:
            self.updated = time.monotonic()
            self.status.setText(time.strftime("%H:%M 更新"))
            self.refresh_btn.setEnabled(True)
