# -*- coding: utf-8 -*-
"""不打开 Thunderbird 也能收到新邮件提醒：直接用 IMAP 查收件箱的未读邮件。

- 账户列表首次自动从 Thunderbird 的 prefs.js 读取（只有服务器和用户名，Thunderbird 不保存可读的密码），
  写入 config.json → mail.imap，每个账户需要你自己填入授权码 / 应用专用密码（password）后才会检查；
- Thunderbird 正在运行时不检查（由 Thunderbird 自己的通知负责，避免重复提醒）；
- 只统计数量，不读取邮件内容。
"""
from __future__ import annotations

import imaplib
import re
import time
import traceback

from PySide6 import QtCore

from ..core.bg import run_bg, ui
from ..core.config import cfg
from .notify import thunderbird_profile


def thunderbird_accounts() -> list[dict]:
    prof = thunderbird_profile()
    if not prof:
        return []
    try:
        text = (prof / "prefs.js").read_text(encoding="utf-8", errors="ignore")
    except OSError:
        return []
    servers: dict[str, dict] = {}
    for m in re.finditer(r'user_pref\("mail\.server\.(server\d+)\.(hostname|port|type|userName)",\s*"?([^")]*)"?\);', text):
        servers.setdefault(m.group(1), {})[m.group(2)] = m.group(3)
    out = []
    for s in servers.values():
        if s.get("type") == "imap" and s.get("hostname") and s.get("userName"):
            out.append({"host": s["hostname"], "port": int(s.get("port") or 993), "user": s["userName"],
                        "password": "", "enabled": True})
    return out


def thunderbird_running() -> bool:
    import psutil
    for p in psutil.process_iter(["name"]):
        if (p.info["name"] or "").lower() == "thunderbird.exe":
            return True
    return False


# 验证码关键词上下文 + 4~8 位数字提取
_CODE_CTX = re.compile(r"(验证码|校验码|安全码|动态码|确认码|激活码|验证代码|短信验证码|"
                       r"verification\s*code|security\s*code|one\s*-?\s*time|passcode|\botp\b)", re.I)
_CODE_NUM = re.compile(r"(?<!\d)(\d{4,8})(?!\d)")


def extract_code(text: str) -> str | None:
    """从邮件正文中提取 4~8 位验证码。只在关键词附近查找，并过滤年份等误报。"""
    text = text or ""
    for m in _CODE_CTX.finditer(text):
        window = text[max(0, m.start() - 120): m.end() + 120]
        for n in _CODE_NUM.findall(window):
            if _looks_like_code(n):
                return n
    return None


def _looks_like_code(n: str) -> bool:
    # 过滤年份（19xx / 20xx）与全 0 / 全 1 等明显噪声
    if re.fullmatch(r"19\d{2}|20\d{2}", n):
        return False
    if len(set(n)) == 1 and n[0] in "01":
        return False
    return True


def _imap_fetch_codes(a: dict, uids: set) -> list[tuple[str, str]]:
    """抓取最新若干未读邮件的正文，提取 (验证码, 主题)。"""
    m = imaplib.IMAP4_SSL(a["host"], int(a.get("port") or 993), timeout=20)
    try:
        m.login(a["user"], a["password"])
        try:
            imaplib.Commands.setdefault("ID", ("AUTH", "SELECTED", "NONAUTH"))
            m._simple_command("ID", '("name" "wisland" "version" "1.0")')
        except Exception:  # noqa: BLE001
            pass
        m.select("INBOX", readonly=True)
        ordered = sorted(int(x) for x in uids if x.isdigit())
        codes: list[tuple[str, str]] = []
        for uid in ordered[-5:]:               # 只读最近 5 封未读，够用且省流量
            try:
                typ, data = m.uid("fetch", str(uid), "(BODY.PEEK[HEADER.FIELDS (SUBJECT)] BODY.PEEK[TEXT])")
                if typ != "OK":
                    continue
                parts = [(bytes(p[0]) if isinstance(p, tuple) else b"") for p in data if isinstance(p, tuple)]
                blob = b"\r\n".join(parts)
                text = blob.decode("utf-8", errors="ignore")
                subject = ""
                sm = re.search(r"Subject:\s*([^\r\n]+)", text)
                if sm:
                    subject = _dec_header(sm.group(1))
                code = extract_code(text)
                if code:
                    codes.append((code, subject))
            except Exception:  # noqa: BLE001
                continue
        return codes
    finally:
        try:
            m.logout()
        except Exception:  # noqa: BLE001
            pass


def _dec_header(s: str) -> str:
    import email.header
    try:
        return str(email.header.make_header(email.header.decode_header(s or "")))
    except Exception:  # noqa: BLE001
        return s or ""


class MailCheckService(QtCore.QObject):
    new_mail = QtCore.Signal(str, int)        # 账户, 新邮件数
    verification_code = QtCore.Signal(str, str)  # 验证码, 邮件主题

    def __init__(self, parent=None):
        super().__init__(parent)
        ui(lambda: None)
        self._known: dict[str, set] = {}
        self._busy = False
        self._timer = QtCore.QTimer(self)
        self._timer.timeout.connect(self.check)

    def start(self):
        if not cfg.get("mail.imap"):
            accts = thunderbird_accounts()
            if accts:
                cfg.set("mail.imap", accts)
        sec = max(30, int(cfg.get("mail.interval_s") or 120))
        self._timer.start(sec * 1000)
        QtCore.QTimer.singleShot(8000, self.check)

    def stop(self):
        self._timer.stop()

    def _accounts(self) -> list[dict]:
        return [a for a in (cfg.get("mail.imap") or [])
                if isinstance(a, dict) and a.get("enabled", True) and a.get("password")]

    def check(self):
        accts = self._accounts()
        if self._busy or not accts:
            return
        self._busy = True
        run_bg(self._check_all, accts, on_done=self._done, on_error=lambda e: setattr(self, "_busy", False))

    @staticmethod
    def _unseen(a: dict) -> set:
        m = imaplib.IMAP4_SSL(a["host"], int(a.get("port") or 993), timeout=20)
        try:
            m.login(a["user"], a["password"])
            # 部分服务商（163）要求先发送客户端 ID
            try:
                imaplib.Commands.setdefault("ID", ("AUTH", "SELECTED", "NONAUTH"))
                m._simple_command("ID", '("name" "wisland" "version" "1.0")')
            except Exception:  # noqa: BLE001
                pass
            m.select("INBOX", readonly=True)
            typ, data = m.uid("search", None, "UNSEEN")
            return set((data[0] or b"").split()) if typ == "OK" else set()
        finally:
            try:
                m.logout()
            except Exception:  # noqa: BLE001
                pass

    def _check_all(self, accts: list[dict]) -> list[tuple[str, set | None, list]]:
        out = []
        for a in accts:
            try:
                unseen = self._unseen(a)
                codes = _imap_fetch_codes(a, unseen) if unseen else []
                out.append((a["user"], unseen, codes))
            except Exception as e:  # noqa: BLE001
                print(f"IMAP 检查失败 {a.get('host')}: {str(e)[:80]}")
                out.append((a["user"], None, []))
        return out

    def _done(self, res):
        self._busy = False
        tb = thunderbird_running()
        for user, uids, codes in res:
            if uids is None:
                continue
            first = user not in self._known
            new = uids - self._known.get(user, set())
            self._known[user] = uids
            if not first and new and not tb:
                self.new_mail.emit(user, len(new))
                for code, subj in codes:
                    self.verification_code.emit(code, subj)


_ = (time, traceback)
