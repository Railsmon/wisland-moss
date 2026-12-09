# -*- coding: utf-8 -*-
"""无线设备与系统电量服务：纯 Win32 ctypes（SetupAPI + HID + Kernel32），零额外重型依赖。

支持：
1. 本机电池（GetSystemPowerStatus）
2. 蓝牙 / BLE GATT 电量（SetupAPI DEVPKEY_BT_BATTERY / BTH_BATTERY2）
3. 标准 HID Battery Strength（UsagePage 0x06 Usage 0x20 / 0x85 0x66）
4. 主流 2.4G 接收器私有协议（只读轮询）：
   - MCHOSE / 迈从 2.4G 鼠标（VID 0x5253 / 0x3837：Feature 0x12 cmd 0x06；0x4D 协议；A5 0x2023；G3 V2；V9 Pro 2）
   - Compx / BY / 凌豹 / AULA / VGN / ATK / Kysona / Redragon（VID 0x3554 / 0x41E4 / 0x373B：20B 0x13 0x4A 键盘与 17B 0x08 0x04 鼠标）
   - 罗技 Logitech Unifying / Bolt / LIGHTSPEED（VID 0x046D HID++ 1.0/2.0）
   - Rongyuan 荣源（VID 0x3151）/ Sinowealth（0x258A:002F）
"""
from __future__ import annotations

import ctypes
import json
import os
import re
import time
import uuid
from ctypes import wintypes

from PySide6 import QtCore

from ..core.bg import run_bg
from ..core.config import DATA_DIR, cfg

_k32 = ctypes.windll.kernel32
_setupapi = ctypes.WinDLL("setupapi")
_hid = ctypes.WinDLL("hid")


class _SYSTEM_POWER_STATUS(ctypes.Structure):
    _fields_ = [
        ("ACLineStatus", ctypes.c_byte),
        ("BatteryFlag", ctypes.c_byte),
        ("BatteryLifePercent", ctypes.c_byte),
        ("SystemStatusFlag", ctypes.c_byte),
        ("BatteryLifeTime", wintypes.DWORD),
        ("BatteryFullLifeTime", wintypes.DWORD),
    ]


_k32.GetSystemPowerStatus.argtypes = [ctypes.POINTER(_SYSTEM_POWER_STATUS)]
_k32.GetSystemPowerStatus.restype = wintypes.BOOL


class _GUID(ctypes.Structure):
    _fields_ = [("Data1", wintypes.DWORD), ("Data2", wintypes.WORD), ("Data3", wintypes.WORD), ("Data4", ctypes.c_ubyte * 8)]


class _DEVPROPKEY(ctypes.Structure):
    _fields_ = [("fmtid", _GUID), ("pid", wintypes.ULONG)]


class _SP_DEVINFO_DATA(ctypes.Structure):
    _fields_ = [("cbSize", wintypes.DWORD), ("ClassGuid", _GUID), ("DevInst", wintypes.DWORD), ("Reserved", ctypes.c_size_t)]


def _guid(s: str) -> _GUID:
    g = _GUID()
    ctypes.memmove(ctypes.byref(g), uuid.UUID(s).bytes_le, 16)
    return g


_DEVPKEY_NAME = _DEVPROPKEY(_guid("{B725F130-47EF-101A-A5F1-02608C9EEBAC}"), 10)
_DEVPKEY_FRIENDLY_NAME = _DEVPROPKEY(_guid("{A45C254E-DF1C-4EFD-8020-67D146A850E0}"), 14)
_DEVPKEY_DEVICE_DESC = _DEVPROPKEY(_guid("{A45C254E-DF1C-4EFD-8020-67D146A850E0}"), 2)
_DEVPKEY_DEVICE_CLASS = _DEVPROPKEY(_guid("{A45C254E-DF1C-4EFD-8020-67D146A850E0}"), 9)
_DEVPKEY_BT_BATTERY = _DEVPROPKEY(_guid("{104EA319-6EE2-4701-BD47-8DDBF425BBE5}"), 2)
_DEVPKEY_BTH_BATTERY2 = _DEVPROPKEY(_guid("{49CD1F76-5626-4B17-A4E8-18B4AA1A2213}"), 10)
_DEVPKEY_BT_ADDR = _DEVPROPKEY(_guid("{2BD67D8B-8BEB-48D5-87E0-6CDA3428040A}"), 1)
_DEVPKEY_CONNECTED = _DEVPROPKEY(_guid("{83DA6326-97A6-4088-9453-A1923F573B29}"), 15)

_DIGCF_PRESENT = 0x2
_DIGCF_ALLCLASSES = 0x4
_DIGCF_DEVICEINTERFACE = 0x10
_BT_CLASS_GUID = _guid("{e0cbf06c-cd8b-4647-bb8a-263b43f0f974}")   # GUID_DEVCLASS_BLUETOOTH
_setupapi.SetupDiGetClassDevsW.argtypes = [ctypes.c_void_p, wintypes.LPCWSTR, wintypes.HWND, wintypes.DWORD]
_setupapi.SetupDiGetClassDevsW.restype = ctypes.c_void_p
_setupapi.SetupDiEnumDeviceInfo.argtypes = [ctypes.c_void_p, wintypes.DWORD, ctypes.POINTER(_SP_DEVINFO_DATA)]
_setupapi.SetupDiEnumDeviceInfo.restype = wintypes.BOOL
_setupapi.SetupDiDestroyDeviceInfoList.argtypes = [ctypes.c_void_p]
_setupapi.SetupDiGetDevicePropertyW.argtypes = [
    ctypes.c_void_p, ctypes.POINTER(_SP_DEVINFO_DATA), ctypes.POINTER(_DEVPROPKEY),
    ctypes.POINTER(wintypes.ULONG), ctypes.c_void_p, wintypes.DWORD, ctypes.POINTER(wintypes.DWORD), wintypes.DWORD,
]
_setupapi.SetupDiGetDevicePropertyW.restype = wintypes.BOOL

# ---------------- HID（2.4G 接收器 / 三模键鼠）电量读取 ----------------
_HID_GUID = "{4D1E55B2-F16F-11CF-88CB-001111000030}"   # 真正的 GUID_DEVINTERFACE_HID（优先由 HidD_GetHidGuid 获取）
_HIDP_STATUS_SUCCESS = 0x00110000
_GENERIC_READ = 0x80000000
_GENERIC_WRITE = 0x40000000
_FILE_SHARE_READ = 0x1
_FILE_SHARE_WRITE = 0x2
_OPEN_EXISTING = 3
_FILE_FLAG_OVERLAPPED = 0x40000000
_INVALID_HANDLE_VALUE = ctypes.c_void_p(-1).value


class _HIDD_ATTRIBUTES(ctypes.Structure):
    _fields_ = [("Size", wintypes.ULONG), ("VendorID", wintypes.USHORT),
                ("ProductID", wintypes.USHORT), ("VersionNumber", wintypes.USHORT)]


class _HIDP_CAPS(ctypes.Structure):
    _fields_ = [
        ("Usage", wintypes.USHORT), ("UsagePage", wintypes.USHORT),
        ("InputReportByteLength", wintypes.USHORT),
        ("OutputReportByteLength", wintypes.USHORT),
        ("FeatureReportByteLength", wintypes.USHORT),
        ("Reserved", wintypes.USHORT * 17),
        ("NumberLinkCollectionNodes", wintypes.USHORT),
        ("NumberInputButtonCaps", wintypes.USHORT),
        ("NumberInputValueCaps", wintypes.USHORT),
        ("NumberInputDataIndices", wintypes.USHORT),
        ("NumberOutputButtonCaps", wintypes.USHORT),
        ("NumberOutputValueCaps", wintypes.USHORT),
        ("NumberOutputDataIndices", wintypes.USHORT),
        ("NumberFeatureButtonCaps", wintypes.USHORT),
        ("NumberFeatureValueCaps", wintypes.USHORT),
        ("NumberFeatureDataIndices", wintypes.USHORT),
    ]


class _SP_DEVICE_INTERFACE_DATA(ctypes.Structure):
    _fields_ = [("cbSize", wintypes.DWORD), ("InterfaceClassGuid", _GUID),
                ("Flags", wintypes.DWORD), ("Reserved", ctypes.c_size_t)]


class _SP_DEVICE_INTERFACE_DETAIL_DATA_W(ctypes.Structure):
    _fields_ = [("cbSize", wintypes.DWORD), ("DevicePath", wintypes.WCHAR * 1)]


class _OVERLAPPED(ctypes.Structure):
    _fields_ = [
        ("Internal", ctypes.c_size_t),
        ("InternalHigh", ctypes.c_size_t),
        ("Offset", wintypes.DWORD),
        ("OffsetHigh", wintypes.DWORD),
        ("hEvent", wintypes.HANDLE),
    ]


_k32.CreateFileW = ctypes.windll.kernel32.CreateFileW
_k32.CreateFileW.restype = wintypes.HANDLE
_k32.CreateFileW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, ctypes.c_void_p,
                             wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
_k32.CloseHandle.argtypes = [wintypes.HANDLE]
_k32.CloseHandle.restype = wintypes.BOOL
_k32.CreateEventW.argtypes = [ctypes.c_void_p, wintypes.BOOL, wintypes.BOOL, wintypes.LPCWSTR]
_k32.CreateEventW.restype = wintypes.HANDLE
_k32.WriteFile.argtypes = [wintypes.HANDLE, ctypes.c_void_p, wintypes.DWORD,
                           ctypes.POINTER(wintypes.DWORD), ctypes.POINTER(_OVERLAPPED)]
_k32.WriteFile.restype = wintypes.BOOL
_k32.ReadFile.argtypes = [wintypes.HANDLE, ctypes.c_void_p, wintypes.DWORD,
                          ctypes.POINTER(wintypes.DWORD), ctypes.POINTER(_OVERLAPPED)]
_k32.ReadFile.restype = wintypes.BOOL
_k32.GetOverlappedResult.argtypes = [wintypes.HANDLE, ctypes.POINTER(_OVERLAPPED),
                                     ctypes.POINTER(wintypes.DWORD), wintypes.BOOL]
_k32.GetOverlappedResult.restype = wintypes.BOOL
_k32.CancelIo.argtypes = [wintypes.HANDLE]
_k32.CancelIo.restype = wintypes.BOOL
_k32.WaitForSingleObject.argtypes = [wintypes.HANDLE, wintypes.DWORD]
_k32.WaitForSingleObject.restype = wintypes.DWORD

_hid.HidD_GetHidGuid.argtypes = [ctypes.POINTER(_GUID)]
_hid.HidD_GetPreparsedData.argtypes = [wintypes.HANDLE, ctypes.POINTER(ctypes.c_void_p)]
_hid.HidD_GetPreparsedData.restype = wintypes.BOOL
_hid.HidD_FreePreparsedData.argtypes = [ctypes.c_void_p]
_hid.HidD_FreePreparsedData.restype = wintypes.BOOL
_hid.HidP_GetCaps.argtypes = [ctypes.c_void_p, ctypes.POINTER(_HIDP_CAPS)]
_hid.HidP_GetCaps.restype = ctypes.c_long
_hid.HidD_GetAttributes.argtypes = [wintypes.HANDLE, ctypes.POINTER(_HIDD_ATTRIBUTES)]
_hid.HidD_GetAttributes.restype = wintypes.BOOL
_hid.HidD_GetProductString.argtypes = [wintypes.HANDLE, wintypes.LPWSTR, wintypes.ULONG]
_hid.HidD_GetProductString.restype = wintypes.BOOL
_hid.HidD_GetInputReport.argtypes = [wintypes.HANDLE, ctypes.c_void_p, wintypes.ULONG]
_hid.HidD_GetInputReport.restype = wintypes.BOOL
_hid.HidD_GetFeature.argtypes = [wintypes.HANDLE, ctypes.c_void_p, wintypes.ULONG]
_hid.HidD_GetFeature.restype = wintypes.BOOL
_hid.HidD_SetFeature.argtypes = [wintypes.HANDLE, ctypes.c_void_p, wintypes.ULONG]
_hid.HidD_SetFeature.restype = wintypes.BOOL
_hid.HidD_SetOutputReport.argtypes = [wintypes.HANDLE, ctypes.c_void_p, wintypes.ULONG]
_hid.HidD_SetOutputReport.restype = wintypes.BOOL
_hid.HidP_GetUsageValue.argtypes = [wintypes.ULONG, wintypes.USHORT, wintypes.USHORT, wintypes.USHORT,
                                    ctypes.POINTER(wintypes.ULONG), ctypes.c_void_p,
                                    ctypes.c_void_p, wintypes.ULONG]
_hid.HidP_GetUsageValue.restype = ctypes.c_long

_setupapi.SetupDiEnumDeviceInterfaces.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.POINTER(_GUID),
                                                  wintypes.DWORD, ctypes.POINTER(_SP_DEVICE_INTERFACE_DATA)]
_setupapi.SetupDiEnumDeviceInterfaces.restype = wintypes.BOOL
_setupapi.SetupDiGetDeviceInterfaceDetailW.argtypes = [ctypes.c_void_p, ctypes.POINTER(_SP_DEVICE_INTERFACE_DATA),
                                                       ctypes.c_void_p, wintypes.DWORD, ctypes.POINTER(wintypes.DWORD),
                                                       ctypes.c_void_p]
_setupapi.SetupDiGetDeviceInterfaceDetailW.restype = wintypes.BOOL


def _hid_guid() -> _GUID:
    g = _GUID()
    try:
        _hid.HidD_GetHidGuid(ctypes.byref(g))
        if g.Data1:
            return g
    except Exception:  # noqa: BLE001
        pass
    return _guid(_HID_GUID)


def _open_hid(path: str, access: int = _GENERIC_READ | _GENERIC_WRITE, overlapped: bool = False):
    flags = _FILE_FLAG_OVERLAPPED if overlapped else 0
    for acc in (access, _GENERIC_READ, 0) if access != 0 else (0,):
        h = _k32.CreateFileW(path, acc, _FILE_SHARE_READ | _FILE_SHARE_WRITE, None, _OPEN_EXISTING, flags, None)
        if h and h != _INVALID_HANDLE_VALUE:
            return h
    return None


def _hid_write(h, data: bytes, timeout_ms: int = 350) -> bool:
    ev = _k32.CreateEventW(None, True, False, None)
    if not ev:
        return False
    try:
        ov = _OVERLAPPED(hEvent=ev)
        buf = (ctypes.c_ubyte * len(data))(*data)
        written = wintypes.DWORD(0)
        ok = _k32.WriteFile(h, buf, len(data), ctypes.byref(written), ctypes.byref(ov))
        if not ok:
            if _k32.GetLastError() != 997:
                return False
            if _k32.WaitForSingleObject(ev, timeout_ms) != 0:
                _k32.CancelIo(h)
                return False
            ok = _k32.GetOverlappedResult(h, ctypes.byref(ov), ctypes.byref(written), False)
        return bool(ok)
    finally:
        _k32.CloseHandle(ev)


def _hid_read(h, length: int, timeout_ms: int = 350) -> bytes | None:
    if length <= 0:
        return None
    ev = _k32.CreateEventW(None, True, False, None)
    if not ev:
        return None
    try:
        ov = _OVERLAPPED(hEvent=ev)
        buf = (ctypes.c_ubyte * length)()
        read = wintypes.DWORD(0)
        ok = _k32.ReadFile(h, buf, length, ctypes.byref(read), ctypes.byref(ov))
        if not ok:
            if _k32.GetLastError() != 997:
                return None
            if _k32.WaitForSingleObject(ev, timeout_ms) != 0:
                _k32.CancelIo(h)
                return None
            ok = _k32.GetOverlappedResult(h, ctypes.byref(ov), ctypes.byref(read), False)
        return bytes(buf[:read.value]) if ok and read.value > 0 else None
    finally:
        _k32.CloseHandle(ev)


def _hid_usage_kind(usage_page: int, usage: int) -> str:
    """按 HID 顶层集合 Usage 归类设备类型。"""
    if usage_page == 0x01:                                   # Generic Desktop
        return {0x02: "mouse", 0x06: "keyboard", 0x04: "gamepad",
                0x05: "gamepad", 0x08: "gamepad", 0x01: "gamepad"}.get(usage, "")
    if usage_page == 0x0C:                                   # Consumer（媒体键/耳机控制）
        return "headset"
    return ""


def _enum_hid_interfaces() -> list[dict]:
    """枚举当前系统所有可见 HID 接口的句柄元数据（路径 / VID / PID / Caps / 产品名）。"""
    out: list[dict] = []
    guid = _hid_guid()
    hdev = _setupapi.SetupDiGetClassDevsW(ctypes.byref(guid), None, None,
                                          _DIGCF_PRESENT | _DIGCF_DEVICEINTERFACE)
    if not hdev or hdev == _INVALID_HANDLE_VALUE:
        return out
    try:
        idx = 0
        while True:
            ifdata = _SP_DEVICE_INTERFACE_DATA()
            ifdata.cbSize = ctypes.sizeof(_SP_DEVICE_INTERFACE_DATA)
            if not _setupapi.SetupDiEnumDeviceInterfaces(hdev, None, ctypes.byref(guid), idx, ctypes.byref(ifdata)):
                break
            idx += 1
            size = wintypes.DWORD()
            _setupapi.SetupDiGetDeviceInterfaceDetailW(hdev, ctypes.byref(ifdata), None, 0,
                                                       ctypes.byref(size), None)
            if size.value <= 4:
                continue
            detail = (ctypes.c_ubyte * size.value)()
            d = ctypes.cast(detail, ctypes.POINTER(_SP_DEVICE_INTERFACE_DETAIL_DATA_W))
            d.contents.cbSize = ctypes.sizeof(_SP_DEVICE_INTERFACE_DETAIL_DATA_W)
            if not _setupapi.SetupDiGetDeviceInterfaceDetailW(hdev, ctypes.byref(ifdata), detail,
                                                              size.value, ctypes.byref(size), None):
                continue
            path = ctypes.wstring_at(ctypes.addressof(d.contents) + 4)
            if not path:
                continue
            h = _open_hid(path, access=0)
            if not h:
                continue
            try:
                attr = _HIDD_ATTRIBUTES()
                attr.Size = ctypes.sizeof(attr)
                if not _hid.HidD_GetAttributes(h, ctypes.byref(attr)):
                    continue
                buf = ctypes.create_unicode_buffer(128)
                name = buf.value.strip() if _hid.HidD_GetProductString(h, buf, ctypes.sizeof(buf)) else ""
                prep = ctypes.c_void_p()
                if not _hid.HidD_GetPreparsedData(h, ctypes.byref(prep)) or not prep.value:
                    continue
                try:
                    caps = _HIDP_CAPS()
                    if _hid.HidP_GetCaps(prep, ctypes.byref(caps)) != _HIDP_STATUS_SUCCESS:
                        continue
                    out.append({
                        "path": path,
                        "vid": int(attr.VendorID),
                        "pid": int(attr.ProductID),
                        "name": name,
                        "up": int(caps.UsagePage),
                        "u": int(caps.Usage),
                        "in_len": int(caps.InputReportByteLength),
                        "out_len": int(caps.OutputReportByteLength),
                        "feat_len": int(caps.FeatureReportByteLength),
                    })
                finally:
                    _hid.HidD_FreePreparsedData(prep)
            finally:
                _k32.CloseHandle(h)
    finally:
        _setupapi.SetupDiDestroyDeviceInfoList(hdev)
    return out


# ---------------- 2.4G 私有协议读取 + 休眠缓存 ----------------
_24G_CACHE_PATH = DATA_DIR / "wireless_cache.json"
_24G_CACHE_TTL_S = 24 * 3600
_24g_cache: dict[str, dict] | None = None

_MCHOSE_REALTEK_PIDS = {0x1001, 0x100A, 0x100B, 0x100C, 0x1012}
_MCHOSE_MODERN_PIDS = {0x1014, 0x1016, 0x1018, 0x102C, 0x102D, 0x4028}
_BY_RECEIVERS = {(0x3554, 0xFA09), (0x3554, 0xFB40), (0x41E4, 0x2001), (0x05AC, 0x024F)}
_BY_MODELS = {
    b"\x03\x00\x00\x00\x02\x1c": "MCHOSE G87",
    b"\x03\x00\x00\x00\x00\x77": "MCHOSE K99",
    b"\x03\x00\x00\x00\x01\xdf": "MCHOSE K99 V2",
    b"\x03\x00\x00\x00\x01\x32": "MCHOSE G98",
    b"\x03\x00\x00\x00\x00\xd6": "MCHOSE X75",
    b"\x0a\x00\x00\x00\x00\x03": "MCHOSE G98 Pro",
    b"\x03\x00\x00\x00\x01\xc6": "MCHOSE X75 V2",
    b"\x03\x00\x00\x00\x01\x15": "MCHOSE G75 Pro",
    b"\x0a\x00\x00\x00\x00\x18": "MCHOSE G98 V2",
    b"\x0a\x00\x00\x00\x00\x2b": "MCHOSE UT98",
    b"\x0a\x00\x00\x00\x00\x01": "MCHOSE Z75",
    b"\x0a\x00\x00\x00\x00\x09": "MCHOSE Z75S",
    b"\x03\x00\x00\x00\x01\xc7": "MCHOSE KX75",
    b"\x03\x00\x00\x00\x01\x74": "MCHOSE GX87",
    b"\x03\x00\x00\x00\x01\xed": "MCHOSE GX87 V2",
    b"\x03\x00\x00\x00\x01\x35": "MCHOSE K87",
    b"\x03\x00\x00\x00\x03\x35": "MCHOSE G75 V2",
    b"\x0a\x00\x00\x00\x00\x34": "MCHOSE G87 V2",
    b"\x03\x00\x00\x00\x00\x6a": "Redragon Horus Pro",
    b"\x03\x00\x00\x00\x03\xda": "Redragon Horus Pro V2",
}


def _load_24g_cache() -> dict[str, dict]:
    global _24g_cache
    if _24g_cache is not None:
        return _24g_cache
    try:
        if _24G_CACHE_PATH.exists():
            data = json.loads(_24G_CACHE_PATH.read_text(encoding="utf-8"))
            if isinstance(data, dict):
                _24g_cache = data
                return _24g_cache
    except Exception:  # noqa: BLE001
        pass
    _24g_cache = {}
    return _24g_cache


def _save_24g_cache(cache: dict[str, dict]) -> None:
    try:
        tmp = _24G_CACHE_PATH.with_suffix(".tmp")
        tmp.write_text(json.dumps(cache, ensure_ascii=False), encoding="utf-8")
        os.replace(tmp, _24G_CACHE_PATH)
    except Exception:  # noqa: BLE001
        pass


def _record_24g(key: str, dev: dict) -> dict:
    cache = _load_24g_cache()
    cache[key] = {
        "name": dev["name"],
        "pct": int(dev["pct"]),
        "kind": dev["kind"],
        "charging": bool(dev.get("charging", False)),
        "ts": time.time(),
    }
    _save_24g_cache(cache)
    return dev


def _cached_24g(key: str, fallback_name: str, fallback_kind: str) -> dict | None:
    cache = _load_24g_cache()
    item = cache.get(key)
    if not isinstance(item, dict):
        return None
    if time.time() - float(item.get("ts") or 0) > _24G_CACHE_TTL_S:
        return None
    pct = item.get("pct")
    if not isinstance(pct, int) or not (0 <= pct <= 100):
        return None
    return {
        "name": str(item.get("name") or fallback_name),
        "pct": pct,
        "kind": str(item.get("kind") or fallback_kind),
        "addr": key,
        "charging": bool(item.get("charging", False)),
        "asleep": True,
        "_src": "hid24g",
    }


def _probe_mchose(iface: dict) -> tuple[str, dict | None]:
    """MCHOSE Realtek 2.4G 鼠标（5253:* / 3837:100x）。返回 ('ok'|'asleep'|'none', dev)。"""
    feat_len = iface["feat_len"]
    if feat_len < 15:
        return "none", None
    h = _open_hid(iface["path"], _GENERIC_READ | _GENERIC_WRITE)
    if not h:
        return "none", None
    try:
        pkt = bytearray([0x12] + [0xFF] * max(64, feat_len - 1))
        pkt[1] = 0x06 ^ 0xFF
        buf = (ctypes.c_ubyte * feat_len)(*pkt[:feat_len])
        if not _hid.HidD_SetFeature(h, buf, feat_len):
            return "none", None
        for _ in range(4):
            time.sleep(0.025)
            rbuf = (ctypes.c_ubyte * feat_len)()
            rbuf[0] = 0x12
            if not _hid.HidD_GetFeature(h, rbuf, feat_len):
                continue
            raw = bytes(rbuf[:14])
            if raw[0] != 0x12 or raw[1] != (0x06 ^ 0xFF):
                continue
            payload = [b ^ 0xFF for b in raw[2:13]]
            if not any(payload):
                return "asleep", None
            pct = int(payload[9])
            if 0 <= pct <= 100:
                charging = bool(payload[10])
                name = _clean_name(iface["name"] or "MCHOSE Mouse")
                return "ok", {
                    "name": name,
                    "pct": pct,
                    "kind": "mouse",
                    "charging": charging,
                    "addr": f"24g:{iface['vid']:04x}:{iface['pid']:04x}",
                    "_src": "hid24g",
                }
    finally:
        _k32.CloseHandle(h)
    return "none", None


def _probe_mchose_modern(iface: dict) -> tuple[str, dict | None]:
    """MCHOSE Nordic 新方案鼠标（0x3837 0x4D 协议）。"""
    out_len, in_len = iface["out_len"], iface["in_len"]
    if out_len < 16 or in_len < 22:
        return "none", None
    h = _open_hid(iface["path"], _GENERIC_READ | _GENERIC_WRITE, overlapped=True)
    if not h:
        return "none", None
    try:
        while _hid_read(h, in_len, 15) is not None:
            pass
        req = bytearray(out_len)
        req[0:8] = b"\x4D\x01\x01\x00\x00\x09\x00\x00"
        c = 0
        for b in req[2:8]:
            c ^= b
        req[8] = c
        if not _hid_write(h, bytes(req), 250):
            return "none", None
        deadline = time.monotonic() + 0.55
        while time.monotonic() < deadline:
            r = _hid_read(h, in_len, 150)
            if not r or len(r) < 10 or r[0] != 0x4D or r[1] != 0x01 or r[4] != 0x00 or r[5] != 0x09:
                continue
            dlen = r[3]
            if dlen == 1 and r[8] == 0xFF:
                return "asleep", None
            if dlen >= 13 and len(r) >= 8 + dlen:
                data = r[8:8 + dlen]
                if data[10] == 0:
                    return "asleep", None
                pct = int(data[12])
                if 0 <= pct <= 100:
                    return "ok", {
                        "name": _clean_name(iface["name"] or "MCHOSE Mouse"),
                        "pct": pct,
                        "kind": "mouse",
                        "charging": data[11] == 1,
                        "addr": f"24g:{iface['vid']:04x}:{iface['pid']:04x}",
                        "_src": "hid24g",
                    }
    finally:
        _k32.CloseHandle(h)
    return "none", None


def _probe_by_keyboard(iface: dict) -> tuple[str, dict | None]:
    """Compx / BY 2.4G 键盘接收器（3554:FA09 / 41E4:2001 等，20 字节报告 0x13 cmd 0x4A）。"""
    in_len, out_len = iface["in_len"], iface["out_len"]
    if in_len < 20 or out_len < 20:
        return "none", None
    h = _open_hid(iface["path"], _GENERIC_READ | _GENERIC_WRITE, overlapped=True)
    if not h:
        return "none", None
    try:
        while _hid_read(h, in_len, 15) is not None:
            pass

        def exchange(cmd: int, deadline_s: float = 0.75) -> bytes | None:
            end = time.monotonic() + deadline_s
            for pkts in (0, 1):
                if time.monotonic() >= end:
                    break
                req = bytearray(out_len)
                req[0] = 0x13
                req[1] = cmd
                req[2] = pkts
                req[19] = sum(req[:19]) & 0xFF
                if not _hid_write(h, bytes(req), 250):
                    return None
                sub_end = min(end, time.monotonic() + 0.38)
                while time.monotonic() < sub_end:
                    r = _hid_read(h, in_len, 120)
                    if not r or len(r) < 20 or r[0] != 0x13 or (r[1] & 0x7F) != cmd:
                        continue
                    if not any(r[4:19]):
                        continue
                    ok_sum = (r[19] == (sum(r[:19]) & 0xFF))
                    ok_mchose = (r[19] == 0 and r[2] == 1 and r[3] == 0)
                    if ok_sum or ok_mchose:
                        return r
            return None

        r = exchange(0x4A, 0.78)
        if not r:
            return "asleep", None
        pct = int(r[5])
        if not (1 <= pct <= 100):
            return "asleep", None
        charging = bool(r[6] & 0xF0)
        name = iface["name"] or ""
        if not name or "2.4g" in name.lower() or "wireless" in name.lower():
            rm = exchange(0x05, 0.35)
            if rm:
                for off in (5, 4):
                    mname = _BY_MODELS.get(bytes(rm[off:off + 6]))
                    if mname:
                        name = mname
                        break
        clean = _clean_name(name)
        if not clean or clean.lower() in ("2.4g", "2.4g wireless receiver", "wireless receiver", "无线设备"):
            clean = "2.4G 无线键盘"
        return "ok", {
            "name": clean,
            "pct": pct,
            "kind": "keyboard",
            "charging": charging,
            "addr": f"24g:{iface['vid']:04x}:{iface['pid']:04x}",
            "_src": "hid24g",
        }
    finally:
        _k32.CloseHandle(h)


def _probe_compx_mouse(iface: dict) -> tuple[str, dict | None]:
    """Compx / Kysona / ATK / VXE / Pulsar / Redragon 2.4G 鼠标（17 字节报告 0x08 cmd 0x04）。"""
    in_len, out_len = iface["in_len"], iface["out_len"]
    if in_len < 17 or out_len < 17:
        return "none", None
    h = _open_hid(iface["path"], _GENERIC_READ | _GENERIC_WRITE, overlapped=True)
    if not h:
        return "none", None
    try:
        while _hid_read(h, in_len, 15) is not None:
            pass
        req = bytearray(max(17, out_len))
        req[0] = 0x08
        req[1] = 0x04
        req[16] = (0x55 - sum(req[:16])) & 0xFF
        if not _hid_write(h, bytes(req), 200):
            return "none", None
        deadline = time.monotonic() + 0.45
        while time.monotonic() < deadline:
            r = _hid_read(h, in_len, 140)
            if not r or len(r) < 17 or r[0] != 0x08 or (r[1] & 0x7F) != 0x04:
                continue
            pct = int(r[6])
            if r[5] == 0:
                return "asleep", None
            if 1 <= pct <= 100:
                raw_name = iface["name"] or "无线鼠标"
                clean = _clean_name(raw_name)
                if clean.lower() in ("2.4g wireless receiver", "wireless receiver"):
                    clean = "2.4G 无线鼠标"
                return "ok", {
                    "name": clean,
                    "pct": pct,
                    "kind": "mouse",
                    "charging": r[7] == 1,
                    "addr": f"24g:{iface['vid']:04x}:{iface['pid']:04x}",
                    "_src": "hid24g",
                }
    finally:
        _k32.CloseHandle(h)
    return "asleep", None


def _probe_logitech_hidpp(iface: dict) -> list[dict]:
    """Logitech Unifying / Bolt / LIGHTSPEED HID++ 2.4G 设备电量读取（只读 HID++ 查询）。"""
    in_len, out_len = iface["in_len"], iface["out_len"]
    if iface["up"] not in (0xFF00, 0xFF43) or out_len < 7 or in_len < 7:
        return []
    h = _open_hid(iface["path"], _GENERIC_READ | _GENERIC_WRITE, overlapped=True)
    if not h:
        return []
    found: list[dict] = []
    try:
        while _hid_read(h, in_len, 10) is not None:
            pass
        rid = 0x11 if (iface["up"] == 0xFF00 and out_len >= 20) else 0x10
        pkt_len = 20 if rid == 0x11 else 7
        if out_len < pkt_len:
            return []

        def xfer(dev_idx: int, feat_idx: int, fn_sw: int, args: bytes = b"") -> bytes | None:
            pkt = bytearray(out_len)
            pkt[0] = rid
            pkt[1] = dev_idx
            pkt[2] = feat_idx
            pkt[3] = fn_sw
            for i, b in enumerate(args):
                if 4 + i < pkt_len:
                    pkt[4 + i] = b
            if not _hid_write(h, bytes(pkt), 120):
                return None
            end = time.monotonic() + 0.16
            while time.monotonic() < end:
                r = _hid_read(h, in_len, 80)
                if not r or len(r) < 7:
                    continue
                if r[0] in (0x10, 0x11) and r[1] == dev_idx and (r[2] == feat_idx or r[2] == 0xFF):
                    return None if r[2] == 0xFF else r
            return None

        # 设备槽 1..6（无线接收器配对设备）及 0xFF（有线/直连）
        for dev_idx in (0x01, 0x02, 0xFF):
            r_root = xfer(dev_idx, 0x00, 0x01, b"\x10\x04")  # IRoot.GetFeature(0x1004 Unified Battery)
            feat = 0x1004
            if not r_root or r_root[4] == 0:
                r_root = xfer(dev_idx, 0x00, 0x01, b"\x10\x00")  # IRoot.GetFeature(0x1000 Battery Level Status)
                feat = 0x1000
            if not r_root or r_root[4] == 0:
                continue
            bat_idx = r_root[4]
            if feat == 0x1004:
                r_bat = xfer(dev_idx, bat_idx, 0x10)
                if r_bat and 0 <= r_bat[4] <= 100:
                    found.append({
                        "name": _clean_name(iface["name"] or "Logitech"),
                        "pct": int(r_bat[4]),
                        "kind": _guess_kind(iface["name"], ""),
                        "charging": r_bat[6] in (1, 2, 3),
                        "addr": f"24g:046d:{iface['pid']:04x}:{dev_idx}",
                        "_src": "hid24g",
                    })
            else:
                r_bat = xfer(dev_idx, bat_idx, 0x00)
                if r_bat and 0 <= r_bat[4] <= 100:
                    found.append({
                        "name": _clean_name(iface["name"] or "Logitech"),
                        "pct": int(r_bat[4]),
                        "kind": _guess_kind(iface["name"], ""),
                        "charging": r_bat[6] in (1, 2, 3, 4),
                        "addr": f"24g:046d:{iface['pid']:04x}:{dev_idx}",
                        "_src": "hid24g",
                    })
            if dev_idx == 0xFF:
                break
    finally:
        _k32.CloseHandle(h)
    return found


def _scan_24g_vendor(ifaces: list[dict]) -> list[dict]:
    """按 VID/PID 对已知 2.4G 接收器接口执行私有电量探测，并用缓存兜底休眠期间的读数。"""
    out: list[dict] = []
    seen_keys: set[str] = set()

    # 检查是否存在同设备下 Apple ID 的 MCHOSE 布局（避免误碰 SONiX）
    mchose_apple = any(
        ic["vid"] == 0x05AC and ic["pid"] == 0x024F and ic["up"] == 0xFF04 and ic["feat_len"] > 0
        for ic in ifaces
    )

    for ic in ifaces:
        vid, pid, up, u = ic["vid"], ic["pid"], ic["up"], ic["u"]
        key = f"24g:{vid:04x}:{pid:04x}"
        if key in seen_keys:
            continue

        # 1) MCHOSE Realtek (5253:* / 3837:100x)
        if up == 0xFF01 and u == 0x0001 and (vid == 0x5253 or (vid == 0x3837 and pid in _MCHOSE_REALTEK_PIDS)):
            st, dev = _probe_mchose(ic)
            if st == "ok" and dev:
                seen_keys.add(key)
                out.append(_record_24g(key, dev))
                continue
            if st == "asleep":
                cached = _cached_24g(key, _clean_name(ic["name"] or "MCHOSE Mouse"), "mouse")
                if cached:
                    seen_keys.add(key)
                    out.append(cached)
                    continue

        # 2) MCHOSE Nordic 新版 (3837:1014 等)
        if vid == 0x3837 and pid in _MCHOSE_MODERN_PIDS and up == 0xFF01 and u == 0x0001:
            st, dev = _probe_mchose_modern(ic)
            if st == "ok" and dev:
                seen_keys.add(key)
                out.append(_record_24g(key, dev))
                continue
            if st == "asleep":
                cached = _cached_24g(key, _clean_name(ic["name"] or "MCHOSE Mouse"), "mouse")
                if cached:
                    seen_keys.add(key)
                    out.append(cached)
                    continue

        # 3) BY / LINGBAO / AULA / MCHOSE 20B 2.4G 键盘接收器 (3554:FA09 等)
        if (vid, pid) in _BY_RECEIVERS and up in (0xFF02, 0xFF04) and u == 0x0002 and ic["in_len"] >= 20 and ic["out_len"] >= 20:
            if (vid, pid) == (0x05AC, 0x024F) and not mchose_apple:
                continue
            st, dev = _probe_by_keyboard(ic)
            if st == "ok" and dev:
                seen_keys.add(key)
                out.append(_record_24g(key, dev))
                continue
            # 3554:FA09 也可能配对了 17B Compx 鼠标（如 VX/Dragonfly/Redragon）
            if st == "asleep" and ic["out_len"] == 20 and vid == 0x3554:
                cached = _cached_24g(key, "2.4G 无线键盘", "keyboard")
                if cached:
                    seen_keys.add(key)
                    out.append(cached)
                    continue

        # 4) Compx / Kysona / ATK / VXE / Pulsar / Redragon 鼠标 (17B report 0x08)
        if up == 0xFF02 and u == 0x0002 and vid in (0x3554, 0x373B, 0x3710, 0x3770) and 17 <= ic["in_len"] <= 20 and 17 <= ic["out_len"] <= 20:
            st, dev = _probe_compx_mouse(ic)
            if st == "ok" and dev:
                seen_keys.add(key)
                out.append(_record_24g(key, dev))
                continue
            if st == "asleep":
                cached = _cached_24g(key, "2.4G 无线鼠标", "mouse")
                if cached:
                    seen_keys.add(key)
                    out.append(cached)
                    continue

        # 5) Logitech HID++ (0x046D)
        if vid == 0x046D and up in (0xFF00, 0xFF43):
            devs = _probe_logitech_hidpp(ic)
            if devs:
                seen_keys.add(key)
                for d in devs:
                    out.append(_record_24g(d["addr"], d))
                continue

    return out


def _read_hid_battery(iface: dict) -> dict | None:
    """从标准 HID 集合读取 Battery Strength(0x06, 0x20) 或 Power Battery(0x85, 0x66)。"""
    in_len, feat_len = iface["in_len"], iface["feat_len"]
    if in_len <= 0 and feat_len <= 0:
        return None
    up, u = iface["up"], iface["u"]
    kind = _hid_usage_kind(up, u) or _guess_kind(iface["name"], "")
    # 只跳过确定不可能带标准电量的虚拟多点触控或主板灯效等集合
    if up == 0x000D:
        return None
    h = _open_hid(iface["path"], _GENERIC_READ | _GENERIC_WRITE)
    if not h:
        return None
    try:
        prep = ctypes.c_void_p()
        if not _hid.HidD_GetPreparsedData(h, ctypes.byref(prep)) or not prep.value:
            return None
        try:
            pct = None
            for rtype, rlen, getter in (
                (0, in_len, _hid.HidD_GetInputReport),
                (2, feat_len, _hid.HidD_GetFeature),
            ):
                if rlen <= 0:
                    continue
                rbuf = (ctypes.c_ubyte * max(rlen, 1))()
                if not getter(h, rbuf, rlen):
                    continue
                for target_up, target_u in ((0x06, 0x20), (0x85, 0x66)):
                    val = wintypes.ULONG()
                    if _hid.HidP_GetUsageValue(rtype, target_up, 0, target_u, ctypes.byref(val), prep, rbuf, rlen) == _HIDP_STATUS_SUCCESS:
                        v = int(val.value)
                        if 0 <= v <= 100:
                            pct = v
                            break
                if pct is not None:
                    break
            if pct is None:
                return None
            return {
                "name": iface["name"] or "无线设备",
                "pct": pct,
                "kind": kind or "device",
                "addr": iface["path"],
                "_src": "hid",
            }
        finally:
            _hid.HidD_FreePreparsedData(prep)
    finally:
        _k32.CloseHandle(h)


_VENDOR_CACHE: list[dict] = []
_VENDOR_CACHE_T = 0.0
_VENDOR_TTL = 120.0          # 2.4G 私有协议轮询较贵，电量变化慢，降频到 2 分钟


def scan_hid_batteries() -> list[dict]:
    """枚举所有 HID 集合：先读取厂商 2.4G 接收器私有协议，再补充标准 HID 电量上报。"""
    global _VENDOR_CACHE, _VENDOR_CACHE_T
    try:
        ifaces = _enum_hid_interfaces()
    except Exception:  # noqa: BLE001
        return []
    now = time.monotonic()
    if not _VENDOR_CACHE or now - _VENDOR_CACHE_T >= _VENDOR_TTL:
        try:
            _VENDOR_CACHE = _scan_24g_vendor(ifaces)
            _VENDOR_CACHE_T = now
        except Exception:  # noqa: BLE001
            pass
    out = list(_VENDOR_CACHE)
    seen_vid_pid = {
        tuple(d.get("addr", "").split(":")[1:3])
        for d in out
        if str(d.get("addr", "")).startswith("24g:")
    }
    for ic in ifaces:
        vp = (f"{ic['vid']:04x}", f"{ic['pid']:04x}")
        if vp in seen_vid_pid:
            continue
        try:
            d = _read_hid_battery(ic)
        except Exception:  # noqa: BLE001
            continue
        if d:
            out.append(d)
    return out


def read_pc_battery() -> dict:
    """读取本机电池状态（台式机无电池时 present=False）。"""
    st = _SYSTEM_POWER_STATUS()
    if not _k32.GetSystemPowerStatus(ctypes.byref(st)):
        return {"present": False, "pct": 0, "charging": False}
    flag = int(st.BatteryFlag) & 0xFF
    pct = int(st.BatteryLifePercent) & 0xFF
    if (flag & 128) or pct > 100:
        return {"present": False, "pct": 0, "charging": False}
    return {"present": True, "pct": pct, "charging": int(st.ACLineStatus) == 1}


def _prop_str(hdev, devinfo, key) -> str:
    ptype = wintypes.ULONG()
    size = wintypes.DWORD()
    _setupapi.SetupDiGetDevicePropertyW(hdev, ctypes.byref(devinfo), ctypes.byref(key),
                                        ctypes.byref(ptype), None, 0, ctypes.byref(size), 0)
    if size.value < 2:
        return ""
    buf = ctypes.create_unicode_buffer(size.value // 2 + 1)
    if _setupapi.SetupDiGetDevicePropertyW(hdev, ctypes.byref(devinfo), ctypes.byref(key),
                                           ctypes.byref(ptype), buf, size.value, ctypes.byref(size), 0):
        return buf.value.strip()
    return ""


def _prop_int(hdev, devinfo, key) -> int | None:
    ptype = wintypes.ULONG()
    buf = (ctypes.c_ubyte * 8)()
    size = wintypes.DWORD()
    if not _setupapi.SetupDiGetDevicePropertyW(hdev, ctypes.byref(devinfo), ctypes.byref(key),
                                               ctypes.byref(ptype), buf, 8, ctypes.byref(size), 0):
        return None
    n = size.value
    if n == 1:
        return int(buf[0])
    if n in (2, 4, 8):
        return int.from_bytes(bytes(buf[:n]), "little")
    if n == 3:
        return int.from_bytes(bytes(buf[:3]), "little")
    return None


def _clean_name(name: str) -> str:
    s = re.sub(r"\s+(Hands-Free.*|Stereo|Avrcp.*|Audio.*|免提.*|立体声.*|蓝牙.*|Bluetooth.*|"
               r"2\.4\s*GHz?|2\.4G|Wireless|无线.*|Dongle|Receiver|接收器.*|USB|Mouse|Mice|Keyboard|"
               r"鼠标|键盘|LE)$", "", name or "", flags=re.I).strip()
    # 再去掉夹在名称里的通用词（如 "2.4G Wireless Receiver"），避免设备名只剩噪声
    s = re.sub(r"\b(?:2\.4\s*G(?:Hz)?|Wireless|Bluetooth|USB|Receiver|Dongle)\b", "", s, flags=re.I)
    s = re.sub(r"\s{2,}", " ", s).strip(" -_")
    return s or (name or "").strip() or "无线设备"


_MOUSE_BRANDS = (
    "rapoo", "雷柏", "dareu", "达尔优", "inphic", "英菲克", "a4tech", "双飞燕", "delux", "多彩",
    "logitech", "罗技", "g304", "g305", "g502", "g703", "deathadder", "炼狱蝰蛇", "viper", "毒蝰",
    "zowie", "卓威", "benq", "明基", "glorious", "finalmouse", "g-wolves", "游狼", "hyperx", "pulsefire",
    "血手幽灵", "bloody", "贱驴", "james donkey", "新贵", "newmen", "钛度", "狼派", "富勒", "fuhlen",
    "摩豹", "motospeed", "雷神", "thunderobot", "apple", "苹果", "magic mouse",
    "迈从", "maicong", "mchose", "machenike", "ajazz", "黑爵",
    "roccat", "冰豹", "madcatz", "美加狮", "pulsar", "lamzu", "attack shark",
    "hp", "惠普", "lenovo", "联想", "dell", "戴尔", "asus", "华硕", "msi", "微星",
    "steelseries", "赛睿", "razer", "雷蛇", "corsair", "海盗船", "logi", "vxe", "atk",
)
_KEYBOARD_BRANDS = (
    "keychron", "hhkb", "ikbc", "ganss", "高斯", "varmilo", "阿米洛", "filco", "斐尔可", "leopold", "利奥博德",
    "durgod", "杜伽", "niz", "宁芝", "cherry", "樱桃", "realforce", "燃风", "腹灵", "vgn", "狼蛛", "aula",
    "魔极客", "akko", "艾酷", "g915", "g913", "黑寡妇", "huntsman", "k70", "apex", "cooler master", "酷冷至尊",
    "凌豹", "lingbao", "royal kludge", "kzzi", "珂芝", "pmo", "wave 75", "wave75",
)
_GAMEPAD_BRANDS = (
    "xbox", "controller", "gamepad", "dualsense", "dualshock", "switch", "手柄", "北通", "飞智", "致动",
    "小鸡", "任天堂", "nintendo", "8bitdo", "八位堂", "拳霸", "莱仕达", "墨将", "谷粒", "gulikit", "良值",
    "powera", "hori",
)
_HEADSET_BRANDS = (
    "head", "airpods", "buds", "ear", "audio", "headset", "bose", "sony", "wh-", "wf-", "耳机", "音箱", "音频",
    "edifier", "漫步者", "hecate", "xiaomi", "小米", "redmi", "红米", "qcy", "huawei", "华为", "honor", "荣耀",
    "oppo", "vivo", "魅族", "万魔", "1more", "soundcore", "声阔", "baseus", "倍思", "绿联", "ugreen",
)


def _guess_kind(name: str, cls: str) -> str:
    low = f"{name} {cls}".lower()
    if any(k in low for k in ("keyboard", "键盘", "keypad", "keychron", "hhkb")):
        return "keyboard"
    if any(k in low for k in ("gamepad", "controller", "手柄", "joystick", "摇杆")):
        return "gamepad"
    if any(k in low for k in ("headset", "headphone", "airpods", "buds", "ear", "audio", "耳机", "音箱", "音频", "hecate")):
        return "headset"
    if any(k in low for k in ("mouse", "鼠标", "trackpad", "触控", "mice")):
        return "mouse"
    for kw in _MOUSE_BRANDS:
        if kw in low:
            return "mouse"
    for kw in _KEYBOARD_BRANDS:
        if kw in low:
            return "keyboard"
    for kw in _GAMEPAD_BRANDS:
        if kw in low:
            return "gamepad"
    for kw in _HEADSET_BRANDS:
        if kw in low:
            return "headset"
    return "device"


def _norm_bt_addr(addr: str) -> str:
    """统一蓝牙地址写法：去掉冒号/连字符并转小写，便于跨设备节点匹配。"""
    return re.sub(r"[^0-9a-f]", "", (addr or "").lower())


def _bt_connected_keys() -> tuple[set[str], set[str]]:
    """收集当前在线（Connected=1）设备的蓝牙地址与名称，用于判断电量节点是否属于在线设备。"""
    addrs: set[str] = set()
    names: set[str] = set()
    hdev = _setupapi.SetupDiGetClassDevsW(ctypes.byref(_BT_CLASS_GUID), None, None, _DIGCF_PRESENT)
    if not hdev or hdev == _INVALID_HANDLE_VALUE:
        return addrs, names
    devinfo = _SP_DEVINFO_DATA()
    devinfo.cbSize = ctypes.sizeof(_SP_DEVINFO_DATA)
    try:
        idx = 0
        while _setupapi.SetupDiEnumDeviceInfo(hdev, idx, ctypes.byref(devinfo)):
            idx += 1
            if not _prop_int(hdev, devinfo, _DEVPKEY_CONNECTED):
                continue
            addr = _prop_str(hdev, devinfo, _DEVPKEY_BT_ADDR)
            if addr:
                addrs.add(_norm_bt_addr(addr))
            name = (_prop_str(hdev, devinfo, _DEVPKEY_FRIENDLY_NAME)
                    or _prop_str(hdev, devinfo, _DEVPKEY_NAME)
                    or _prop_str(hdev, devinfo, _DEVPKEY_DEVICE_DESC))
            if name:
                names.add(name.casefold())
    finally:
        _setupapi.SetupDiDestroyDeviceInfoList(hdev)
    return addrs, names


def scan_wireless_devices() -> list[dict]:
    """扫描当前已连接且支持电量上报的无线/蓝牙（含 BLE）与 2.4G 接收器设备列表。"""
    hdev = _setupapi.SetupDiGetClassDevsW(ctypes.byref(_BT_CLASS_GUID), None, None, _DIGCF_PRESENT)
    if not hdev or hdev == _INVALID_HANDLE_VALUE:
        return []
    devinfo = _SP_DEVINFO_DATA()
    devinfo.cbSize = ctypes.sizeof(_SP_DEVINFO_DATA)
    by_key: dict[str, dict] = {}
    rows: list[dict] = []
    try:
        idx = 0
        while _setupapi.SetupDiEnumDeviceInfo(hdev, idx, ctypes.byref(devinfo)):
            idx += 1
            b1 = _prop_int(hdev, devinfo, _DEVPKEY_BT_BATTERY)
            b2 = _prop_int(hdev, devinfo, _DEVPKEY_BTH_BATTERY2)
            pct = None
            src = ""
            rank = 0
            for val, s, r in ((b1, "bt", 3), (b2, "bth", 2)):
                if val is not None and 0 <= val <= 100:
                    pct, src, rank = val, s, r
                    break
            if pct is None:
                continue
            raw_name = (_prop_str(hdev, devinfo, _DEVPKEY_FRIENDLY_NAME)
                        or _prop_str(hdev, devinfo, _DEVPKEY_NAME)
                        or _prop_str(hdev, devinfo, _DEVPKEY_DEVICE_DESC))
            if not raw_name:
                continue
            name = _clean_name(raw_name)
            cls = _prop_str(hdev, devinfo, _DEVPKEY_DEVICE_CLASS)
            rows.append({
                "name": name,
                "pct": pct,
                "kind": _guess_kind(name, cls),
                "cls": cls,
                "addr": _prop_str(hdev, devinfo, _DEVPKEY_BT_ADDR),
                "conn": _prop_int(hdev, devinfo, _DEVPKEY_CONNECTED),
                "_src": src,
                "_rank": rank,
            })
    finally:
        _setupapi.SetupDiDestroyDeviceInfoList(hdev)

    # 同一副蓝牙耳机/音箱在系统里会拆成 A2DP、HFP、BLE 等多个节点，电量属性通常只落在
    # 其中一个节点上，而该节点的 Connected 可能为 0。只要同地址还有节点在线，就认为在线。
    need = any(r["conn"] == 0 for r in rows)
    live_addrs, live_names = _bt_connected_keys() if need else (set(), set())

    for r in rows:
        if r["conn"] == 0:
            key_addr = _norm_bt_addr(r["addr"])
            if key_addr:
                if key_addr not in live_addrs:
                    continue
            elif r["name"].casefold() not in live_names:
                continue
        dedup = (_norm_bt_addr(r["addr"]) or r["name"]).casefold()
        cur = by_key.get(dedup)
        if cur is None or r["_rank"] > cur.get("_rank", 0):
            by_key[dedup] = r

    out = []
    for v in by_key.values():
        v.pop("_src", None)
        v.pop("_rank", None)
        v.pop("conn", None)
        v.pop("cls", None)
        v.setdefault("charging", False)
        out.append(v)

    existing = {d["name"].casefold() for d in out}
    for hd in scan_hid_batteries():
        is_vendor_24g = hd.get("_src") == "hid24g"
        hd["name"] = _clean_name(hd.get("name", "")) or "无线设备"
        key = hd["name"].casefold()
        if key in existing or (not is_vendor_24g and key in ("无线设备",)):
            continue
        if not (0 <= int(hd.get("pct", -1)) <= 100):
            continue
        hd.pop("_src", None)
        existing.add(key)
        out.append(hd)
    out.sort(key=lambda d: d["name"].lower())
    return out


class WirelessService(QtCore.QObject):
    """定期采集本机与无线设备电量，发出 updated(dict) 与 low_battery(dict)。"""
    updated = QtCore.Signal(dict)
    low_battery = QtCore.Signal(dict)

    def __init__(self, parent=None):
        super().__init__(parent)
        self.state: dict = {"pc": {"present": False, "pct": 0, "charging": False}, "devices": [], "time": 0.0}
        self._busy = False
        self._alerted: set[str] = set()
        self._timer = QtCore.QTimer(self)
        self._timer.timeout.connect(self.refresh)

    def start(self):
        sec = max(5, int(cfg.get("wireless.interval_s") or 15))
        self._timer.start(sec * 1000)
        self.refresh()

    def stop(self):
        self._timer.stop()

    def refresh(self):
        if self._busy:
            return
        self._busy = True
        run_bg(self._probe, on_done=self._on_done, on_error=lambda _e: setattr(self, "_busy", False))

    @staticmethod
    def _probe() -> dict:
        return {"pc": read_pc_battery(), "devices": scan_wireless_devices(), "time": time.time()}

    def _on_done(self, data: dict):
        self._busy = False
        aliases = {str(k): str(v) for k, v in (cfg.get("wireless.aliases") or {}).items()}
        hidden = {str(x).casefold() for x in (cfg.get("wireless.hidden") or [])}
        devs = []
        for dev in data.get("devices") or []:
            key = (dev.get("addr") or dev.get("name") or "").casefold()
            name = (dev.get("addr") or dev.get("name") or "").strip()
            if key in hidden or name.casefold() in hidden:
                continue
            alias = aliases.get(dev.get("addr")) or aliases.get(dev.get("name")) or aliases.get(name)
            if alias:
                dev["name"] = alias
            devs.append(dev)
        data["devices"] = devs
        self.state = data
        self.updated.emit(data)
        if cfg.get("wireless.low_alert", True):
            th_default = int(cfg.get("wireless.low_pct") or 20)
            thresholds = {str(k): int(v) for k, v in (cfg.get("wireless.thresholds") or {}).items()}
            active_keys = set()
            for dev in devs:
                k = (dev.get("addr") or dev.get("name") or "").casefold()
                active_keys.add(k)
                th = thresholds.get(dev.get("addr")) or thresholds.get(dev.get("name")) or th_default
                if dev.get("pct", 100) <= th and k not in self._alerted:
                    self._alerted.add(k)
                    self.low_battery.emit(dev)
            self._alerted &= active_keys
