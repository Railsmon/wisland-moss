# -*- coding: utf-8 -*-
"""Wi-Fi 网络列表与连接：netsh wlan。

只在用户主动打开「WLAN」子页面或点刷新时才调用：Windows 11 24H2 起读取 Wi-Fi 列表
算作「访问位置」，轮询会让任务栏位置图标反复闪，所以这里不做任何定时轮询。
"""
from __future__ import annotations

import ctypes
import re
from ctypes import wintypes

from PySide6 import QtCore

from ..core.bg import run_bg, run_hidden

_SSID_RE = re.compile(r"^\s*SSID\s+\d+\s*:\s*(.*)$")
_CUR_SSID_RE = re.compile(r"^\s*SSID\s*:\s*(.+?)\s*$")
_AUTH_RE = re.compile(r"^\s*(?:身份验证|Authentication)\s*:\s*(.+?)\s*$", re.I)
_STATE_RE = re.compile(r"^\s*(?:状态|State)\s*:\s*(.+?)\s*$", re.I)
_SIGNAL_RE = re.compile(r"(\d{1,3})\s*%")


def _decode(b: bytes) -> str:
    for enc in ("utf-8", "gbk", "cp936", "mbcs"):
        try:
            return b.decode(enc)
        except Exception:  # noqa: BLE001
            continue
    return b.decode("utf-8", "ignore")


def _run(args: list[str], timeout: float = 12.0) -> tuple[int, str]:
    try:
        r = run_hidden(args, timeout=timeout)
    except Exception as e:  # noqa: BLE001
        return 1, f"命令执行失败：{e}"
    return int(r.returncode or 0), _decode(r.stdout or b"") + _decode(r.stderr or b"")


def _parse_networks(text: str) -> list[dict]:
    """解析 `netsh wlan show networks mode=bssid`：每个 SSID 取最强 BSSID 的信号。"""
    out: list[dict] = []
    cur: dict | None = None
    for line in text.splitlines():
        m = _SSID_RE.match(line)
        if m:
            if cur is not None:
                out.append(cur)
            cur = {"ssid": m.group(1).strip(), "signal": 0, "auth": ""}
            continue
        if cur is None:
            continue
        m = _AUTH_RE.match(line)
        if m and not cur["auth"]:
            cur["auth"] = m.group(1).strip()
            continue
        m = _SIGNAL_RE.search(line)
        if m:
            cur["signal"] = max(cur["signal"], int(m.group(1)))
    if cur is not None:
        out.append(cur)
    return [d for d in out if d["ssid"]]


def _parse_current(text: str) -> dict:
    cur: dict = {"ssid": "", "signal": None, "state": ""}
    for line in text.splitlines():
        m = _CUR_SSID_RE.match(line)
        if m and not cur["ssid"]:
            cur["ssid"] = m.group(1).strip()
            continue
        m = _STATE_RE.match(line)
        if m and not cur["state"]:
            cur["state"] = m.group(1).strip()
            continue
        if cur["signal"] is None:
            m = _SIGNAL_RE.search(line)
            if m:
                cur["signal"] = int(m.group(1))
    return cur


# ---------------- 位置权限诊断（读取注册表，只为提示更准确） ----------------
_CONSENT = r"SOFTWARE\Microsoft\Windows\CurrentVersion\CapabilityAccessManager\ConsentStore\location"


def _reg_value(path: str, name: str = "Value"):
    try:
        import winreg
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, path) as k:
            return winreg.QueryValueEx(k, name)[0]
    except Exception:  # noqa: BLE001
        return None


def location_hint() -> tuple[str, str]:
    """返回 (一句话原因, 具体是哪一层被关)。

    Windows 11 把 Wi-Fi 扫描结果当位置数据：netsh 与 WlanGetAvailableNetworkList 都会返回
    拒绝（实测 rc=5），而系统自己的快速设置面板属于系统组件，不受此限制——这就是
    「系统里有网络列表、第三方软件读不到」的原因。
    """
    master = _reg_value(_CONSENT)                     # Allow / Deny / Prompt
    desk = _reg_value(_CONSENT + r"\NonPackaged")     # 桌面应用单独开关
    pol = _reg_value(r"SOFTWARE\Policies\Microsoft\Windows\LocationAndSensors", "DisableLocation")
    if pol == 1:
        return "位置服务被组策略禁用（需要管理员放开）", "policy"
    if master == "Deny":
        return "「位置服务」总开关是关的", "master"
    if desk == "Deny":
        return "「让桌面应用访问你的位置」是关的", "desktop"
    if master in (None, "Prompt"):
        return "位置服务没有允许给桌面应用", "unknown"
    return "", "ok"


# ---------------- 已保存的网络（不需要位置权限） ----------------
class _GUID(ctypes.Structure):
    _fields_ = [("Data1", wintypes.DWORD), ("Data2", wintypes.WORD),
                ("Data3", wintypes.WORD), ("Data4", ctypes.c_ubyte * 8)]


class _IFACE(ctypes.Structure):
    _fields_ = [("guid", _GUID), ("desc", wintypes.WCHAR * 256), ("state", wintypes.DWORD)]


class _IFACE_LIST(ctypes.Structure):
    _fields_ = [("n", wintypes.DWORD), ("i", wintypes.DWORD), ("info", _IFACE * 1)]


class _PROFILE(ctypes.Structure):
    _fields_ = [("name", wintypes.WCHAR * 256), ("flags", wintypes.DWORD)]


class _PROFILE_LIST(ctypes.Structure):
    _fields_ = [("n", wintypes.DWORD), ("i", wintypes.DWORD), ("info", _PROFILE * 1)]


def saved_profiles() -> list[str]:
    """已保存（曾经连过）的 SSID，WlanGetProfileList 不需要位置权限。"""
    try:
        w = ctypes.WinDLL("wlanapi.dll")
        h = wintypes.HANDLE()
        neg = wintypes.DWORD()
        if w.WlanOpenHandle(2, None, ctypes.byref(neg), ctypes.byref(h)) != 0:
            return []
        try:
            pl = ctypes.POINTER(_IFACE_LIST)()
            if w.WlanEnumInterfaces(h, None, ctypes.byref(pl)) != 0:
                return []
            if pl.contents.n == 0:
                return []
            arr = ctypes.cast(pl.contents.info, ctypes.POINTER(_IFACE))
            g = arr[0].guid
            pr = ctypes.POINTER(_PROFILE_LIST)()
            if w.WlanGetProfileList(h, ctypes.byref(g), None, ctypes.byref(pr)) != 0:
                return []
            items = ctypes.cast(pr.contents.info, ctypes.POINTER(_PROFILE))
            out = [items[i].name for i in range(pr.contents.n)]
            w.WlanFreeMemory(pr)
            w.WlanFreeMemory(pl)
            return [s for s in out if s]
        finally:
            w.WlanCloseHandle(h, None)
    except Exception:  # noqa: BLE001
        return []


def scan_networks() -> dict:
    """返回 {ok, message, current:{ssid,signal,state}, networks:[{ssid,signal,auth,connected}]}。

    没有位置权限时：ok=False + need_location=True + saved_only=True，
    networks 退化为「已保存的网络」（WlanGetProfileList 不需要位置权限），保证列表不留白。
    """
    code, text = _run(["netsh", "wlan", "show", "networks", "mode=bssid"])
    low = text.lower()
    _, itext = _run(["netsh", "wlan", "show", "interfaces"])
    cur = _parse_current(itext)
    state = (cur.get("state") or "").lower()
    if "location permission" in low or "位置" in text:
        # Windows 11 起读取 Wi-Fi 列表算作「访问位置」：netsh 直接拒绝（WlanGetAvailableNetworkList 同样返回 5）
        why, layer = location_hint()
        nets = [{"ssid": s, "signal": None, "auth": "已保存",
                 "connected": bool(cur.get("ssid")) and s == cur.get("ssid"), "saved": True}
                for s in saved_profiles()]
        nets.sort(key=lambda d: (not d["connected"], d["ssid"].lower()))
        return {"ok": False, "need_location": True, "saved_only": True, "layer": layer,
                "message": why or "读取 Wi-Fi 列表需要开启位置服务",
                "current": cur, "networks": nets}
    if "wlansvc" in low or "无线自动配置" in text:
        return {"ok": False, "message": "无线自动配置服务（WlanSvc）没有运行",
                "current": cur, "networks": []}
    if "software off" in low or "software off" in (state or "") or "软件" in itext and "关闭" in itext:
        return {"ok": False, "message": "无线网卡处于「软件关闭」状态，先打开 WLAN 开关",
                "current": cur, "networks": []}
    if code != 0 or not text.strip():
        return {"ok": False, "message": "读取 Wi-Fi 列表失败（无线网卡可能已关闭）",
                "current": cur, "networks": []}
    nets = _parse_networks(text)
    ssid = cur.get("ssid") or ""
    for n in nets:
        n["connected"] = bool(ssid) and n["ssid"] == ssid
    nets.sort(key=lambda d: (not d["connected"], -d["signal"], d["ssid"].lower()))
    return {"ok": True, "message": "", "current": cur, "networks": nets}


def has_profile(ssid: str) -> bool:
    code, _ = _run(["netsh", "wlan", "show", "profile", f"name={ssid}"], timeout=8)
    return code == 0


def connect_ssid(ssid: str) -> dict:
    if not has_profile(ssid):
        return {"ok": False, "action": "connect", "ssid": ssid,
                "message": f"「{ssid}」还没有保存过密码，请先在系统设置里连接一次"}
    code, text = _run(["netsh", "wlan", "connect", f"name={ssid}"], timeout=15)
    ok = code == 0 and "成功" in text or code == 0 and "success" in text.lower()
    if ok:
        return {"ok": True, "action": "connect", "ssid": ssid, "message": f"正在连接「{ssid}」"}
    line = next((ln.strip() for ln in reversed(text.splitlines()) if ln.strip()), "")
    return {"ok": False, "action": "connect", "ssid": ssid,
            "message": f"连接「{ssid}」失败：{line or '未知错误'}"}


def disconnect() -> dict:
    code, text = _run(["netsh", "wlan", "disconnect"], timeout=10)
    ok = code == 0
    line = next((ln.strip() for ln in reversed(text.splitlines()) if ln.strip()), "")
    return {"ok": ok, "action": "disconnect", "message": "已断开 Wi-Fi" if ok else f"断开失败：{line}"}


class WifiService(QtCore.QObject):
    """把 netsh 调用放到后台线程，结果用信号回到主线程。"""

    scanned = QtCore.Signal(dict)       # scan_networks() 的结果
    action_done = QtCore.Signal(dict)   # connect_ssid() / disconnect() 的结果

    def scan(self):
        run_bg(scan_networks,
               on_done=lambda d: self.scanned.emit(d or {}),
               on_error=lambda e: self.scanned.emit(
                   {"ok": False, "message": f"读取 Wi-Fi 列表失败：{e}", "current": {}, "networks": []}))

    def connect(self, ssid: str):
        run_bg(connect_ssid, ssid,
               on_done=lambda d: self.action_done.emit(d or {}),
               on_error=lambda e: self.action_done.emit(
                   {"ok": False, "action": "connect", "ssid": ssid, "message": f"连接失败：{e}"}))

    def disconnect(self):
        run_bg(disconnect,
               on_done=lambda d: self.action_done.emit(d or {}),
               on_error=lambda e: self.action_done.emit(
                   {"ok": False, "action": "disconnect", "message": f"断开失败：{e}"}))
