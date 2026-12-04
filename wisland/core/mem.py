# -*- coding: utf-8 -*-
"""Windows 内存裁剪小工具：将冷启动和已释放对象的内存页移出工作集。"""
from __future__ import annotations

import ctypes
import gc
import sys
from ctypes import wintypes

if sys.platform == "win32":
    _k32 = ctypes.windll.kernel32
    _k32.GetCurrentProcess.restype = wintypes.HANDLE
    _k32.SetProcessWorkingSetSize.argtypes = [wintypes.HANDLE, ctypes.c_size_t, ctypes.c_size_t]
    _k32.SetProcessWorkingSetSize.restype = wintypes.BOOL
else:
    _k32 = None


def trim_working_set(collect: bool = True) -> bool:
    """回收 Python 垃圾并通知 Windows 裁剪当前进程工作集。"""
    if collect:
        gc.collect()
    if _k32 is None:
        return False
    try:
        h = _k32.GetCurrentProcess()
        return bool(_k32.SetProcessWorkingSetSize(h, ctypes.c_size_t(-1), ctypes.c_size_t(-1)))
    except Exception:  # noqa: BLE001
        return False
