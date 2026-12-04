# -*- coding: utf-8 -*-
"""生成「灵动moss」品牌启动器 + 开始菜单快捷方式。

背景：软件由 runtime\\pythonw.exe 启动，所以开始菜单 / 任务管理器里显示的都是
Python 的图标和名字。这里做两件事：

1. 复制 pythonw.exe 为 runtime\\灵动moss.exe，并替换其中的图标资源（RT_ICON /
   RT_GROUP_ICON）与版本信息（RT_VERSION），让资源管理器、开始菜单、任务管理器
   都显示灵动moss 的图标与名称。
2. 用 IShellLink（ctypes）创建/更新开始菜单快捷方式与安装目录快捷方式。
"""
from __future__ import annotations

import ctypes
import os
import shutil
import struct
import sys
from ctypes import wintypes
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
RUNTIME = ROOT / "runtime"
APP_NAME = "灵动moss"
EXE_NAME = "灵动moss.exe"

RT_ICON, RT_GROUP_ICON, RT_VERSION = 3, 14, 16
LANG = 0x0409


# --------------------------------------------------------------------------- 图标
def _parse_ico(data: bytes) -> list[dict]:
    _, typ, count = struct.unpack("<HHH", data[:6])
    if typ != 1:
        raise ValueError("不是 ICO 文件")
    out = []
    for i in range(count):
        w, h, cc, rsv, planes, bpp, size, off = struct.unpack("<BBBBHHII", data[6 + 16 * i:22 + 16 * i])
        out.append({"w": w, "h": h, "cc": cc, "planes": planes, "bpp": bpp,
                    "data": data[off:off + size]})
    return out


def _group_bytes(images: list[dict], first_id: int) -> bytes:
    out = bytearray(struct.pack("<HHH", 0, 1, len(images)))
    for idx, im in enumerate(images):
        out += struct.pack("<BBBBHHIH", im["w"], im["h"], im["cc"], 0,
                           im["planes"], im["bpp"], len(im["data"]), first_id + idx)
    return bytes(out)


# ----------------------------------------------------------------- 版本信息资源
def _pad4(b: bytes) -> bytes:
    return b + b"\x00" * ((4 - len(b) % 4) % 4)


def _ver_node(key: str, value: bytes, value_len: int, wtype: int, children: bytes = b"") -> bytes:
    """构造 VS_VERSIONINFO 节点。所有对齐都以「节点起始」为基准（含 6 字节头）。"""
    body = bytearray(key.encode("utf-16-le") + b"\x00\x00")

    def pad(buf: bytearray) -> None:
        buf += b"\x00" * ((4 - (6 + len(buf)) % 4) % 4)

    pad(body)
    if value:
        body += value
        pad(body)
    body += children
    total = 6 + len(body)
    body += b"\x00" * ((4 - total % 4) % 4)
    total = 6 + len(body)
    return struct.pack("<HHH", total, value_len, wtype) + bytes(body)


def _ver_string(key: str, value: str) -> bytes:
    raw = value.encode("utf-16-le") + b"\x00\x00"
    return _ver_node(key, raw, len(raw) // 2, 1)


def version_bytes(version: str = "1.0.0.0") -> bytes:
    parts = [int(x) for x in (version.split(".") + ["0"] * 4)[:4]]
    fixed = struct.pack("<13I",
                        0xFEEF04BD, 0x00010000,
                        (parts[0] << 16) | parts[1], (parts[2] << 16) | parts[3],
                        (parts[0] << 16) | parts[1], (parts[2] << 16) | parts[3],
                        0x3F, 0, 0x40004, 1, 0, 0, 0)
    strings = [
        ("CompanyName", "灵动moss"),
        ("FileDescription", APP_NAME),
        ("FileVersion", version),
        ("InternalName", "wisland"),
        ("LegalCopyright", "灵动moss"),
        ("OriginalFilename", EXE_NAME),
        ("ProductName", APP_NAME),
        ("ProductVersion", version),
    ]
    table = b"".join(_ver_string(k, v) for k, v in strings)
    table = _ver_node("040904B0", b"", 0, 1, table)      # 与资源语言 0x0409 对应
    sfi = _ver_node("StringFileInfo", b"", 0, 1, table)
    var = _ver_node("VarFileInfo", b"", 0, 1,
                    _ver_node("Translation", struct.pack("<HH", LANG, 1200), 4, 0))
    return _ver_node("VS_VERSION_INFO", fixed, len(fixed), 0, sfi + var)


# ------------------------------------------------------------------ 资源写入
def _api():
    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    k32.BeginUpdateResourceW.argtypes = [wintypes.LPCWSTR, wintypes.BOOL]
    k32.BeginUpdateResourceW.restype = ctypes.c_void_p
    k32.UpdateResourceW.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p,
                                    wintypes.WORD, ctypes.c_void_p, wintypes.DWORD]
    k32.UpdateResourceW.restype = wintypes.BOOL
    k32.EndUpdateResourceW.argtypes = [ctypes.c_void_p, wintypes.BOOL]
    k32.EndUpdateResourceW.restype = wintypes.BOOL
    return k32


def _upd(k32, h, rtype, name, data: bytes | None) -> bool:
    if data is None:
        return bool(k32.UpdateResourceW(h, rtype, name, LANG, None, 0))
    buf = ctypes.create_string_buffer(data, len(data))
    return bool(k32.UpdateResourceW(h, rtype, name, LANG, buf, len(data)))


def patch_exe(src: Path, dst: Path, ico: bytes) -> None:
    images = _parse_ico(ico)
    shutil.copy2(src, dst)
    k32 = _api()
    h = k32.BeginUpdateResourceW(str(dst), False)
    if not h:
        raise OSError(f"BeginUpdateResource 失败: {ctypes.get_last_error()}")
    try:
        first_id = 1
        # 直接覆盖 1 号图标组及其引用的图标资源（pythonw.exe 自带的 Python 图标）
        for idx, im in enumerate(images):
            if not _upd(k32, h, RT_ICON, first_id + idx, im["data"]):
                raise OSError(f"写入 RT_ICON 失败: {ctypes.get_last_error()}")
        if not _upd(k32, h, RT_GROUP_ICON, 1, _group_bytes(images, first_id)):
            raise OSError(f"写入 RT_GROUP_ICON 失败: {ctypes.get_last_error()}")
        # 版本信息：替换成灵动moss，任务管理器才会显示正确名称
        if not _upd(k32, h, RT_VERSION, 1, version_bytes()):
            raise OSError(f"写入 RT_VERSION 失败: {ctypes.get_last_error()}")
    finally:
        if not k32.EndUpdateResourceW(h, False):
            raise OSError(f"EndUpdateResource 失败: {ctypes.get_last_error()}")


# ------------------------------------------------------------------- 快捷方式
class _GUID(ctypes.Structure):
    _fields_ = [("Data1", wintypes.DWORD), ("Data2", wintypes.WORD),
                ("Data3", wintypes.WORD), ("Data4", ctypes.c_ubyte * 8)]


def _guid(s: str) -> _GUID:
    import uuid
    return _GUID.from_buffer_copy(uuid.UUID(s).bytes_le)


CLSID_SHELLLINK = _guid("{00021401-0000-0000-C000-000000000046}")
IID_ISHELLLINKW = _guid("{000214F9-0000-0000-C000-000000000046}")
IID_IPERSISTFILE = _guid("{0000010B-0000-0000-C000-000000000046}")
CLSCTX_INPROC_SERVER = 1


def _call(ptr, index: int, restype, *argtypes):
    vtbl = ctypes.cast(ptr, ctypes.POINTER(ctypes.POINTER(ctypes.c_void_p))).contents
    proto = ctypes.WINFUNCTYPE(restype, ctypes.c_void_p, *argtypes)
    return proto(vtbl[index])


def create_shortcut(lnk: Path, target: Path, args: str, workdir: Path,
                    icon: Path | None, desc: str = "") -> None:
    ole32 = ctypes.WinDLL("ole32", use_last_error=True)
    ole32.CoInitialize(None)
    p = ctypes.c_void_p()
    hr = ole32.CoCreateInstance(ctypes.byref(CLSID_SHELLLINK), None, CLSCTX_INPROC_SERVER,
                                ctypes.byref(IID_ISHELLLINKW), ctypes.byref(p))
    if hr != 0 or not p:
        raise OSError(f"CoCreateInstance(ShellLink) 失败: 0x{hr & 0xFFFFFFFF:08X}")
    try:
        _call(p, 20, ctypes.c_long, wintypes.LPCWSTR, wintypes.DWORD)(p, str(target), 0)  # SetPath
        _call(p, 11, ctypes.c_long, wintypes.LPCWSTR)(p, args)                           # SetArguments
        _call(p, 9, ctypes.c_long, wintypes.LPCWSTR)(p, str(workdir))                    # SetWorkingDirectory
        if desc:
            _call(p, 7, ctypes.c_long, wintypes.LPCWSTR)(p, desc)                        # SetDescription
        if icon:
            _call(p, 17, ctypes.c_long, wintypes.LPCWSTR, ctypes.c_int)(p, str(icon), 0)  # SetIconLocation
        _call(p, 15, ctypes.c_long, ctypes.c_int)(p, 1)                                   # SetShowCmd(SW_SHOWNORMAL)
        pf = ctypes.c_void_p()
        hr = _call(p, 0, ctypes.c_long, ctypes.POINTER(_GUID),
                   ctypes.POINTER(ctypes.c_void_p))(p, ctypes.byref(IID_IPERSISTFILE), ctypes.byref(pf))
        if hr != 0 or not pf:
            raise OSError(f"QueryInterface(IPersistFile) 失败: 0x{hr & 0xFFFFFFFF:08X}")
        lnk.parent.mkdir(parents=True, exist_ok=True)
        hr = _call(pf, 6, ctypes.c_long, wintypes.LPCWSTR, wintypes.BOOL)(pf, str(lnk), True)
        _call(pf, 2, ctypes.c_ulong)(pf)          # Release
        if hr != 0:
            raise OSError(f"IPersistFile.Save 失败: 0x{hr & 0xFFFFFFFF:08X}")
    finally:
        _call(p, 2, ctypes.c_ulong)(p)
        ole32.CoUninitialize()


# ------------------------------------------------------------------------- 主流程
def build() -> None:
    src = RUNTIME / "pythonw.exe"
    if not src.is_file():
        raise SystemExit("找不到 runtime\\pythonw.exe")
    ico_path = ROOT / "icon.ico"
    if not ico_path.is_file():
        raise SystemExit("找不到 icon.ico，请先启动一次灵动moss 生成图标")
    dst = RUNTIME / EXE_NAME
    patch_exe(src, dst, ico_path.read_bytes())
    print(f"启动器已生成：{dst}")

    run_pyw = ROOT / "run.pyw"
    exe = dst
    targets = [
        (Path(os.environ["APPDATA"]) / "Microsoft/Windows/Start Menu/Programs" / f"{APP_NAME}.lnk", "开始菜单"),
        (ROOT / f"{APP_NAME}.lnk", "安装目录"),
    ]
    for lnk, label in targets:
        create_shortcut(lnk, exe, f'-B "{run_pyw}"', ROOT, exe, APP_NAME)
        print(f"{label}快捷方式：{lnk}")

    old_dir = Path(os.environ["APPDATA"]) / "Microsoft/Windows/Start Menu/Programs/Wisland"
    if old_dir.is_dir():
        for f in old_dir.glob("*.lnk"):
            f.unlink()
        try:
            old_dir.rmdir()
            print("已清理旧的 Wisland 开始菜单文件夹")
        except OSError:
            pass


if __name__ == "__main__":
    build()
