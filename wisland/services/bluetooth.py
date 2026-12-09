# -*- coding: utf-8 -*-
"""蓝牙设备枚举与配对：WinRT DeviceInformation（AssociationEndpoint）。

能力：
1. 列出已配对蓝牙设备（经典蓝牙 / BLE 都包含）；
2. 主动扫描附近处于配对模式的设备；
3. 对选中的设备发起配对（Just Works / 确认式），并回传结果状态。

说明：配对只在系统允许的情况下才会成功；需要 PIN 或按键确认的设备可能返回
AUTHENTICATION_FAILURE / NOT_READY_TO_PAIR，此时面板会提示去系统蓝牙设置完成。
"""
from __future__ import annotations

import asyncio
import traceback

from PySide6 import QtCore

from ..core.bg import run_bg

try:
    from winrt.windows.devices.enumeration import (
        DeviceInformation,
        DeviceInformationKind,
        DevicePairingKinds,
    )
    from winrt.windows.devices.bluetooth import BluetoothDevice
except Exception:  # noqa: BLE001
    traceback.print_exc()
    DeviceInformation = None
    BluetoothDevice = None


_STATUS_TEXT = {
    0: "配对成功",
    1: "设备还没准备好，请让耳机进入配对模式后重试",
    2: "设备未配对",
    3: "该设备已经配对过",
    4: "设备拒绝连接",
    5: "配对已被取消",
    6: "蓝牙硬件异常",
    7: "认证超时",
    8: "系统不允许认证",
    9: "认证失败",
    10: "设备不支持可用的服务",
    11: "设备不支持配对",
    12: "拒绝访问（请检查蓝牙权限）",
    13: "认证数据无效",
    14: "重复配对请求",
    19: "配对失败",
}


def _run(coro, timeout: float):
    return asyncio.run(asyncio.wait_for(coro, timeout))


async def _paired_async() -> list[dict]:
    if DeviceInformation is None or BluetoothDevice is None:
        return []
    selector = BluetoothDevice.get_device_selector_from_pairing_state(True)
    found = await DeviceInformation.find_all_async(
        selector, None, DeviceInformationKind.ASSOCIATION_ENDPOINT)
    out: list[dict] = []
    for info in list(found or []):
        try:
            paired = bool(info.pairing.is_paired) if info.pairing is not None else True
        except Exception:  # noqa: BLE001
            paired = True
        out.append({"id": info.id, "name": info.name or "蓝牙设备", "paired": paired,
                    "connected": await _connected_async(info.id)})
    return out


async def _connected_async(device_id: str) -> bool:
    """读取设备当前是否已连接（BluetoothConnectionStatus.CONNECTED == 1）。"""
    if BluetoothDevice is None:
        return False
    try:
        dev = await BluetoothDevice.from_id_async(device_id)
        if dev is None:
            return False
        st = dev.connection_status
        try:
            return int(st) == 1
        except Exception:  # noqa: BLE001
            s = str(st).upper()
            return s.endswith("CONNECTED") and "DISCONNECTED" not in s
    except Exception:  # noqa: BLE001
        return False


async def _scan_async(seconds: float) -> list[dict]:
    if DeviceInformation is None or BluetoothDevice is None:
        return []
    selector = BluetoothDevice.get_device_selector_from_pairing_state(False)
    found: dict[str, dict] = {}
    done = asyncio.Event()
    watcher = DeviceInformation.create_watcher(
        selector, None, DeviceInformationKind.ASSOCIATION_ENDPOINT)

    def on_added(_sender, info):
        try:
            if info.id and info.id not in found:
                found[info.id] = {"id": info.id, "name": info.name or "蓝牙设备", "paired": False,
                                 "connected": False}
        except Exception:  # noqa: BLE001
            pass

    def on_completed(*_args):
        done.set()

    watcher.add_added(on_added)
    watcher.add_enumeration_completed(on_completed)
    watcher.start()
    try:
        await asyncio.wait_for(done.wait(), max(2.0, seconds))
    except asyncio.TimeoutError:
        pass
    finally:
        try:
            watcher.stop()
        except Exception:  # noqa: BLE001
            pass
    return list(found.values())


async def _pair_async(device_id: str) -> dict:
    if DeviceInformation is None:
        return {"ok": False, "message": "当前环境不支持蓝牙配对"}
    info = await DeviceInformation.create_from_id_async(device_id)
    if info is None or info.pairing is None:
        return {"ok": False, "message": "设备已不可用，请重新扫描"}
    if info.pairing.is_paired:
        return {"ok": True, "already": True, "message": "该设备已经配对"}
    result = await info.pairing.pair_async(DevicePairingKinds.CONFIRM_ONLY)
    status = int(result.status) if result is not None else 19
    ok = status in (0, 3)
    return {"ok": ok, "status": status,
            "message": _STATUS_TEXT.get(status, f"配对失败（状态 {status}）")}


class BluetoothService(QtCore.QObject):
    """把 WinRT 的异步蓝牙操作放到后台线程，结果用信号回到主线程。"""

    paired = QtCore.Signal(list)      # 已配对设备列表
    scanned = QtCore.Signal(list)     # 附近可配对设备列表
    pair_done = QtCore.Signal(dict)   # {ok, status, message}
    error = QtCore.Signal(str)

    def load_paired(self):
        run_bg(lambda: _run(_paired_async(), 12),
               on_done=lambda d: self.paired.emit(d or []),
               on_error=lambda e: self.error.emit(f"读取已配对设备失败：{e}"))

    def scan_nearby(self, seconds: float = 8.0):
        run_bg(lambda: _run(_scan_async(seconds), max(3.0, seconds + 3)),
               on_done=lambda d: self.scanned.emit(d or []),
               on_error=lambda e: self.error.emit(f"扫描失败：{e}"))

    def pair(self, device_id: str):
        run_bg(lambda: _run(_pair_async(device_id), 45),
               on_done=lambda d: self.pair_done.emit(d or {"ok": False, "message": "配对没有返回结果"}),
               on_error=lambda e: self.pair_done.emit({"ok": False, "message": f"配对失败：{e}"}))
