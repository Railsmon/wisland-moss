# -*- coding: utf-8 -*-
"""独立快速启动页面：支持拖放应用图标（.exe/.lnk/.url 等）与文件夹添加到启动器并点击启动。"""
from __future__ import annotations

import ctypes
import os
import subprocess
import uuid
from ctypes import wintypes

from PySide6 import QtCore, QtGui, QtWidgets

from ...core.bg import launch, run_bg, run_hidden
from ...core.config import cfg, expand
from ..anim import clamp
from ..theme import G, W, icon_font, theme, ui_font
from ..widgets import Hoverable, IconButton, Label, PillButton, ScrollArea, hbox, painter, vbox
from .base import Page
from .system import styled_menu

Qt = QtCore.Qt

_shell32 = ctypes.windll.shell32
_user32 = ctypes.windll.user32
_ole32 = ctypes.windll.ole32


class _SHFILEINFOW(ctypes.Structure):
    _fields_ = [
        ("hIcon", wintypes.HICON),
        ("iIcon", ctypes.c_int),
        ("dwAttributes", wintypes.DWORD),
        ("szDisplayName", wintypes.WCHAR * 260),
        ("szTypeName", wintypes.WCHAR * 80),
    ]


_SHGFI_ICON = 0x100
_SHGFI_PIDL = 0x8
_SHGFI_LARGEICON = 0x0
_SHGFI_SYSICONINDEX = 0x4000
_SHIL_EXTRALARGE = 2
_SHIL_JUMBO = 4
_ILD_TRANSPARENT = 0x1
_shell32.SHGetFileInfoW.argtypes = [
    ctypes.c_void_p, wintypes.DWORD, ctypes.POINTER(_SHFILEINFOW), wintypes.UINT, wintypes.UINT
]
_shell32.SHGetFileInfoW.restype = ctypes.c_size_t
_shell32.SHParseDisplayName.argtypes = [
    wintypes.LPCWSTR, ctypes.c_void_p, ctypes.POINTER(ctypes.c_void_p), wintypes.DWORD, ctypes.POINTER(wintypes.DWORD)
]
_shell32.SHParseDisplayName.restype = ctypes.c_long
_ole32.CoTaskMemFree.argtypes = [ctypes.c_void_p]
_shell32.SHGetImageList.argtypes = [ctypes.c_int, ctypes.c_void_p, ctypes.POINTER(ctypes.c_void_p)]
_shell32.SHGetImageList.restype = ctypes.c_long
_shell32.ExtractIconExW.argtypes = [
    wintypes.LPCWSTR, ctypes.c_int, ctypes.POINTER(wintypes.HICON), ctypes.POINTER(wintypes.HICON), wintypes.UINT
]
_shell32.ExtractIconExW.restype = wintypes.UINT
_user32.DestroyIcon.argtypes = [wintypes.HICON]


class _GUID(ctypes.Structure):
    _fields_ = [("Data1", wintypes.DWORD), ("Data2", wintypes.WORD), ("Data3", wintypes.WORD), ("Data4", ctypes.c_ubyte * 8)]

    @classmethod
    def from_str(cls, s: str) -> "_GUID":
        g = cls()
        ctypes.memmove(ctypes.byref(g), uuid.UUID(s).bytes_le, 16)
        return g


_CLSID_ShellLink = _GUID.from_str("{00021401-0000-0000-C000-000000000046}")
_IID_IShellLinkW = _GUID.from_str("{000214F9-0000-0000-C000-000000000046}")
_IID_IPersistFile = _GUID.from_str("{0000010B-0000-0000-C000-000000000046}")
_IID_IImageList = _GUID.from_str("{46EB5926-582E-4017-9FDF-E8998DAA0950}")


def _win_norm(path: str) -> str:
    """Win32 Shell API 必须使用反斜杠；保留 shell: 与 ::{CLSID} 特殊路径。"""
    s = str(path or "").strip()
    if not s or s.startswith(("shell:", "::")):
        return s
    return os.path.normpath(s)


def _pixmap_from_hicon(hicon: int, size: int) -> QtGui.QPixmap | None:
    if not hicon:
        return None
    try:
        img = QtGui.QImage.fromHICON(int(hicon))
        if img.isNull():
            return None
        pm = QtGui.QPixmap.fromImage(img)
        if size and (pm.width() > size or pm.height() > size):
            pm = pm.scaled(size, size, Qt.AspectRatioMode.KeepAspectRatio, Qt.TransformationMode.SmoothTransformation)
        return pm
    except Exception:  # noqa: BLE001
        return None


def _is_tiny_jumbo(img: QtGui.QImage) -> bool:
    """旧软件只有 32x32 图标时，SHIL_JUMBO 会把它缩在 256x256 左上角并留下大片透明空白。"""
    w, h = img.width(), img.height()
    if w < 128 or h < 128:
        return False
    step = max(8, w // 12)
    for y in range(h // 2, h, step):
        for x in range(w // 2, w, step):
            if img.pixelColor(x, y).alpha() > 8:
                return False
    return True


def _url_icon_spec(path: str) -> tuple[str, int] | None:
    """解析 .url 快捷方式里的 IconFile / IconIndex。"""
    if not path.lower().endswith(".url") or not os.path.isfile(path):
        return None
    try:
        txt = open(path, "r", encoding="utf-8", errors="ignore").read()
        icon_file = ""
        icon_idx = 0
        for line in txt.splitlines():
            k, _, v = line.partition("=")
            kl = k.strip().lower()
            if kl == "iconfile":
                icon_file = expand(v.strip().strip('"'))
            elif kl == "iconindex":
                try:
                    icon_idx = int(v.strip())
                except ValueError:
                    icon_idx = 0
        if icon_file and os.path.exists(_win_norm(icon_file)):
            return _win_norm(icon_file), icon_idx
    except OSError:
        pass
    return None


def file_icon(path: str, size: int = 96) -> QtGui.QPixmap | None:
    """使用 Win32 Shell ImageList / SHGetFileInfoW 获取高分辨率应用、快捷方式或文件夹图标。"""
    win_path = _win_norm(path)
    if not win_path:
        return None
    is_shell = win_path.startswith(("shell:", "::"))
    if not is_shell and not os.path.exists(win_path):
        return None
    try:
        _ole32.CoInitializeEx(None, 2)
    except Exception:  # noqa: BLE001
        pass

    if not is_shell and win_path.lower().endswith(".url"):
        spec = _url_icon_spec(win_path)
        if spec:
            ifile, idx = spec
            large, small = wintypes.HICON(), wintypes.HICON()
            try:
                if _shell32.ExtractIconExW(ifile, idx, ctypes.byref(large), ctypes.byref(small), 1) > 0:
                    hi = large.value or small.value
                    pm = _pixmap_from_hicon(hi, size)
                    if pm is not None:
                        return pm
            finally:
                for h in (large, small):
                    if h.value:
                        _user32.DestroyIcon(h)

    pidl = ctypes.c_void_p()
    target_arg: object = ctypes.c_wchar_p(win_path)
    extra_flag = 0
    if is_shell:
        spec_name = win_path if win_path.startswith("shell:") else f"shell:{win_path}" if win_path.startswith("::") else win_path
        if _shell32.SHParseDisplayName(spec_name, None, ctypes.byref(pidl), 0, None) == 0 and pidl.value:
            target_arg = pidl.value
            extra_flag = _SHGFI_PIDL

    try:
        info = _SHFILEINFOW()
        res_idx = _shell32.SHGetFileInfoW(target_arg, 0, ctypes.byref(info), ctypes.sizeof(info),
                                          _SHGFI_SYSICONINDEX | extra_flag)
        if res_idx and info.iIcon >= 0:
            for shil in ((_SHIL_JUMBO, _SHIL_EXTRALARGE) if size > 48 else (_SHIL_EXTRALARGE,)):
                iml = ctypes.c_void_p()
                if _shell32.SHGetImageList(shil, ctypes.byref(_IID_IImageList), ctypes.byref(iml)) == 0 and iml.value:
                    hi = wintypes.HICON()
                    try:
                        vt = ctypes.cast(iml, ctypes.POINTER(ctypes.POINTER(ctypes.c_void_p))).contents
                        get_icon = ctypes.WINFUNCTYPE(
                            ctypes.c_long, ctypes.c_void_p, ctypes.c_int, wintypes.UINT, ctypes.POINTER(wintypes.HICON)
                        )(vt[10])
                        if get_icon(iml, info.iIcon, _ILD_TRANSPARENT, ctypes.byref(hi)) == 0 and hi.value:
                            img = QtGui.QImage.fromHICON(int(hi.value))
                            if not img.isNull() and not (shil == _SHIL_JUMBO and _is_tiny_jumbo(img)):
                                pm = QtGui.QPixmap.fromImage(img)
                                if size and (pm.width() > size or pm.height() > size):
                                    pm = pm.scaled(size, size, Qt.AspectRatioMode.KeepAspectRatio,
                                                   Qt.TransformationMode.SmoothTransformation)
                                return pm
                    except Exception:  # noqa: BLE001
                        pass
                    finally:
                        if hi.value:
                            _user32.DestroyIcon(hi)
                        try:
                            vt = ctypes.cast(iml, ctypes.POINTER(ctypes.POINTER(ctypes.c_void_p))).contents
                            ctypes.WINFUNCTYPE(wintypes.ULONG, ctypes.c_void_p)(vt[2])(iml)
                        except Exception:  # noqa: BLE001
                            pass

        info2 = _SHFILEINFOW()
        res = _shell32.SHGetFileInfoW(target_arg, 0, ctypes.byref(info2), ctypes.sizeof(info2),
                                      _SHGFI_ICON | _SHGFI_LARGEICON | extra_flag)
        if res and info2.hIcon:
            try:
                pm = _pixmap_from_hicon(info2.hIcon, size)
                if pm is not None:
                    return pm
            finally:
                _user32.DestroyIcon(info2.hIcon)
    finally:
        if pidl.value:
            _ole32.CoTaskMemFree(pidl)

    if not is_shell and win_path.lower().endswith(".lnk"):
        target = resolve_lnk_target(win_path)
        if target and _win_norm(target) != win_path:
            return file_icon(target, size)
    return None


def resolve_lnk_target(path: str) -> str:
    """用轻量的 ctypes COM 解析 .lnk 快捷方式指向的目标路径（失败返回空串）。"""
    if not path or not path.lower().endswith(".lnk") or not os.path.isfile(path):
        return ""
    sl = ctypes.c_void_p()
    pf = ctypes.c_void_p()
    try:
        _ole32.CoInitializeEx(None, 2)
        if _ole32.CoCreateInstance(ctypes.byref(_CLSID_ShellLink), None, 1,
                                   ctypes.byref(_IID_IShellLinkW), ctypes.byref(sl)) != 0 or not sl.value:
            return ""
        vt_sl = ctypes.cast(sl, ctypes.POINTER(ctypes.POINTER(ctypes.c_void_p))).contents
        # IUnknown::QueryInterface = 0
        qi = ctypes.WINFUNCTYPE(ctypes.c_long, ctypes.c_void_p, ctypes.POINTER(_GUID), ctypes.POINTER(ctypes.c_void_p))(vt_sl[0])
        if qi(sl, ctypes.byref(_IID_IPersistFile), ctypes.byref(pf)) != 0 or not pf.value:
            return ""
        vt_pf = ctypes.cast(pf, ctypes.POINTER(ctypes.POINTER(ctypes.c_void_p))).contents
        # IPersistFile::Load = 5 (pszFileName, dwMode)
        load_fn = ctypes.WINFUNCTYPE(ctypes.c_long, ctypes.c_void_p, wintypes.LPCWSTR, wintypes.DWORD)(vt_pf[5])
        if load_fn(pf, path, 0) != 0:
            return ""
        # IShellLinkW::GetPath = 3 (pszFile, cch, pfd, fFlags)
        buf = ctypes.create_unicode_buffer(1024)
        get_path = ctypes.WINFUNCTYPE(ctypes.c_long, ctypes.c_void_p, wintypes.LPWSTR, ctypes.c_int,
                                      ctypes.c_void_p, wintypes.DWORD)(vt_sl[3])
        if get_path(sl, buf, 1024, None, 0) == 0 and buf.value:
            return buf.value
    except Exception:  # noqa: BLE001
        return ""
    finally:
        for ptr in (pf, sl):
            if ptr and ptr.value:
                vt = ctypes.cast(ptr, ctypes.POINTER(ctypes.POINTER(ctypes.c_void_p))).contents
                ctypes.WINFUNCTYPE(wintypes.ULONG, ctypes.c_void_p)(vt[2])(ptr)
    return ""


def make_launch_entry(raw_path: str) -> dict:
    """把拖放进来的文件、快捷方式或文件夹转为 launcher 配置条目。"""
    norm = os.path.normpath(raw_path)
    if os.path.isdir(norm):
        name = os.path.basename(norm) or norm
        return {"name": name, "path": norm.replace("\\", "/"), "kind": "folder"}
    base = os.path.basename(norm)
    stem, ext = os.path.splitext(base)
    low = ext.lower()
    name = stem if low in (".lnk", ".url", ".exe", ".bat", ".cmd") and stem else base
    entry: dict = {"name": name, "path": norm.replace("\\", "/")}
    if low == ".exe":
        entry["exe"] = base
    elif low == ".lnk":
        target = resolve_lnk_target(norm)
        if target.lower().endswith(".exe"):
            entry["exe"] = os.path.basename(target)
    return entry


_appx_cache: dict[str, str] = {}


def resolve_appx(spec: str, cb):
    """"appx:包名/相对路径" -> 安装目录下的文件路径（后台查询，结果缓存）。"""
    name, _, rel = spec[5:].partition("/")
    if name in _appx_cache:
        cb(os.path.join(_appx_cache[name], rel))
        return

    def q():
        r = run_hidden(["powershell", "-NoProfile", "-Command", f"(Get-AppxPackage -Name '{name}').InstallLocation"])
        return (r.stdout or b"").decode("utf-8", "ignore").strip().splitlines()[0] if r.stdout else ""

    def done(loc):
        if loc:
            _appx_cache[name] = loc
            cb(os.path.join(loc, rel))
    run_bg(q, on_done=done)


class LaunchTile(Hoverable):
    """快速启动卡片：显示应用 / 文件夹图标与名称，点击启动，右上角可移除。"""
    removed = QtCore.Signal()
    moved_first = QtCore.Signal()
    renamed = QtCore.Signal(str)

    def __init__(self, index: int, item: dict, opener=None, parent=None):
        super().__init__(parent)
        self.index = index
        self.item = item
        self.opener = opener
        self.path = expand(item.get("path", ""))
        self.is_folder = item.get("kind") == "folder" or os.path.isdir(self.path)
        icon_spec = item.get("icon", "")
        self.pm: QtGui.QPixmap | None = None
        if str(icon_spec).startswith("appx:"):
            resolve_appx(icon_spec, self._set_icon)
        else:
            self.pm = file_icon(expand(icon_spec) or self.path, size=96)
        self.setFixedHeight(84)
        self.setMouseTracking(True)
        self._hot_del = False
        name = item.get("name") or os.path.basename(self.path) or self.path
        self.setToolTip(f"{name}\n{self.path}")
        self.clicked.connect(self.run)
        self.right_clicked.connect(self._show_menu)

    def _set_icon(self, path):
        self.pm = file_icon(path, size=96)
        self.update()

    def _del_rect(self) -> QtCore.QRectF:
        return QtCore.QRectF(self.width() - 24, 5, 19, 19)

    def mouseMoveEvent(self, e):
        hot = self._del_rect().contains(e.position())
        if hot != self._hot_del:
            self._hot_del = hot
            self.update()

    def leaveEvent(self, e):
        self._hot_del = False
        super().leaveEvent(e)

    def mouseReleaseEvent(self, e):
        if e.button() == Qt.MouseButton.LeftButton and self._del_rect().contains(e.position()):
            self.removed.emit()
            return
        super().mouseReleaseEvent(e)

    def run(self):
        if self.is_folder:
            if os.path.isdir(self.path):
                os.startfile(self.path)  # noqa: S606
                if self.opener is not None:
                    self.opener(self.path, None, None, folder=True)
            return
        args = self.item.get("args") or []
        if isinstance(args, str):
            args = args.split()
        if self.opener is not None:
            self.opener(self.path, self.item.get("exe"), args, folder=False)
        else:
            launch(self.path, args)

    def _reveal(self):
        if os.path.exists(self.path):
            subprocess.Popen(["explorer", "/select," + os.path.normpath(self.path)])
        elif os.path.isdir(os.path.dirname(self.path)):
            os.startfile(os.path.dirname(self.path))  # noqa: S606

    def _rename(self):
        p = self.parentWidget()
        while p is not None and not isinstance(p, Page):
            p = p.parentWidget()
        isl = p.island if isinstance(p, Page) else None
        if isl:
            isl.locks.add("dialog")
            isl.request_focus()
        try:
            cur = self.item.get("name") or os.path.basename(self.path)
            text, ok = QtWidgets.QInputDialog.getText(self, "重命名", "显示名称：", text=cur)
        finally:
            if isl:
                isl.release_focus()
                isl.locks.discard("dialog")
        if ok and text.strip():
            self.renamed.emit(text.strip())

    def _show_menu(self):
        p = self.parentWidget()
        while p is not None and not isinstance(p, Page):
            p = p.parentWidget()
        isl = p.island if isinstance(p, Page) else None
        m = styled_menu(self)
        m.addAction("打开文件夹" if self.is_folder else "启动").triggered.connect(self.run)
        m.addAction("在资源管理器中显示").triggered.connect(self._reveal)
        if self.index > 0:
            m.addAction("移到最前").triggered.connect(self.moved_first.emit)
        m.addAction("重命名").triggered.connect(self._rename)
        m.addSeparator()
        m.addAction("移除").triggered.connect(self.removed.emit)
        if isl:
            isl.locks.add("menu")
            m.aboutToHide.connect(lambda: isl.locks.discard("menu"))
        m.popup(QtGui.QCursor.pos())

    def paintEvent(self, e):
        p = painter(self)
        r = QtCore.QRectF(self.rect()).adjusted(1, 1, -1, -1)
        sc = self.press_scale()
        p.translate(r.center())
        p.scale(sc, sc)
        p.translate(-r.center())
        p.setPen(Qt.PenStyle.NoPen)
        p.setBrush(theme.card(0.7 + 0.7 * self._hover.x))
        p.drawRoundedRect(r, 14, 14)

        icon_box = QtCore.QRectF(r.center().x() - 19, r.y() + 9, 38, 38)
        if self.pm is not None:
            p.setRenderHint(QtGui.QPainter.RenderHint.SmoothPixmapTransform, True)
            p.drawPixmap(icon_box.toRect(), self.pm)
        else:
            p.setFont(icon_font(22))
            p.setPen(theme.accent if self.is_folder else theme.text(0.85))
            p.drawText(icon_box, Qt.AlignmentFlag.AlignCenter, G.FOLDER if self.is_folder else G.APPS)

        name = self.item.get("name") or os.path.basename(self.path) or "?"
        p.setFont(ui_font(12, W.Medium))
        p.setPen(theme.text())
        fm = QtGui.QFontMetrics(p.font())
        tr = QtCore.QRectF(r.x() + 6, r.bottom() - 28, r.width() - 12, 22)
        p.drawText(tr, Qt.AlignmentFlag.AlignCenter,
                   fm.elidedText(name, Qt.TextElideMode.ElideRight, int(tr.width())))

        if self._hover.x > 0.08:
            dr = self._del_rect()
            if self._hot_del:
                p.setPen(Qt.PenStyle.NoPen)
                p.setBrush(theme.hover())
                p.drawEllipse(dr)
            p.setFont(icon_font(10))
            p.setPen(theme.text(0.9 if self._hot_del else 0.45 * self._hover.x))
            p.drawText(dr, Qt.AlignmentFlag.AlignCenter, G.CLOSE)


class LaunchPage(Page):
    key, glyph, title, height = "launch", G.APPS, "快速启动", 240

    def __init__(self, ctx):
        super().__init__(ctx)
        self.setAcceptDrops(True)
        self._dropping = False
        self.count = Label("", 11.5, level=3)
        self.dock_btn = PillButton("开启底部 Dock", G.APPS, height=28)
        self.dock_btn.setToolTip("在屏幕下方显示 / 隐藏 Nexus 风格 Dock 栏（含悬停放大动画与倒影）")
        self.dock_cfg_btn = IconButton(G.GEAR, 28, 12, "Dock 栏样式与透明度设置")
        self.add_app_btn = PillButton("添加应用", G.ADD, height=28)
        self.add_dir_btn = PillButton("添加文件夹", G.FOLDER, height=28)
        self.dock_btn.clicked.connect(self._toggle_dock)
        self.dock_cfg_btn.clicked.connect(self._open_dock_settings)
        self.add_app_btn.clicked.connect(self._pick_app)
        self.add_dir_btn.clicked.connect(self._pick_folder)
        dock = getattr(ctx, "dock", None)
        if dock is not None and hasattr(dock, "enabled_changed"):
            dock.enabled_changed.connect(self._sync_dock_btn)

        self.sc = ScrollArea()
        self.grid = QtWidgets.QGridLayout(self.sc.inner)
        self.grid.setContentsMargins(0, 0, 4, 0)
        self.grid.setSpacing(8)

        self.empty_hint = Label("将桌面应用图标、快捷方式或文件夹拖放到此处", 13, level=3,
                                align=Qt.AlignmentFlag.AlignCenter, wrap=True)
        self.setLayout(vbox(
            hbox(self.count, None, self.dock_btn, self.dock_cfg_btn, self.add_app_btn, self.add_dir_btn, spacing=6),
            (self.sc, 1),
            self.empty_hint,
            spacing=8,
        ))
        self._sync_dock_btn(bool(cfg.get("dock.enabled", False)))
        self.build_launcher()

    def _open_dock_settings(self):
        dock = getattr(self.ctx, "dock", None)
        if dock is not None and hasattr(dock, "settings_requested"):
            dock.settings_requested.emit()

    def _sync_dock_btn(self, on: bool):
        self.dock_btn.primary = bool(on)
        self.dock_btn.set_text("底部 Dock · 开" if on else "开启底部 Dock")
        self.dock_btn.update()

    def _toggle_dock(self):
        dock = getattr(self.ctx, "dock", None)
        on = not bool(cfg.get("dock.enabled", False))
        if on:
            cfg.set("dock.edge", "bottom", save=False)
        if dock is not None:
            dock.set_enabled(on)
            dock.rebuild()
        else:
            cfg.set("dock.enabled", on)
        self._sync_dock_btn(on)

    def _sync_dock_items(self):
        dock = getattr(self.ctx, "dock", None)
        if dock is not None:
            dock.rebuild()

    def build_launcher(self):
        self._sync_dock_btn(bool(cfg.get("dock.enabled", False)))
        while self.grid.count():
            it = self.grid.takeAt(0)
            if it.widget():
                it.widget().deleteLater()
        items = list(cfg.get("launcher") or [])
        cols = 4
        for i, item in enumerate(items):
            tile = LaunchTile(i, item, self._open)
            tile.removed.connect(lambda idx=i: self._remove(idx))
            tile.moved_first.connect(lambda idx=i: self._move_first(idx))
            tile.renamed.connect(lambda name, idx=i: self._rename(idx, name))
            self.grid.addWidget(tile, i // cols, i % cols)
        for c in range(cols):
            self.grid.setColumnStretch(c, 1)
        self.grid.setRowStretch((len(items) + cols - 1) // cols + 1, 1)
        has = len(items) > 0
        self.sc.setVisible(has)
        self.empty_hint.setVisible(not has)
        self.count.setText(f"共 {len(items)} 项 · 支持拖放应用与文件夹" if has else "拖放应用图标或文件夹即可启动")
        rows = max(1, (len(items) + cols - 1) // cols)
        self.set_height(int(clamp(46 + rows * 92, 176, 350)))

    def _open(self, path, exe=None, args=None, folder: bool = False):
        if folder:
            if self.island:
                self.island.collapse()
            return
        res = self.ctx.windows.open_or_focus(path, exe, args)
        if res in ("focused", "launched") and self.island:
            self.island.collapse()

    def _remove(self, idx: int):
        items = list(cfg.get("launcher") or [])
        if 0 <= idx < len(items):
            items.pop(idx)
            cfg.set("launcher", items)
            self.build_launcher()
            self._sync_dock_items()

    def _move_first(self, idx: int):
        items = list(cfg.get("launcher") or [])
        if 0 < idx < len(items):
            items.insert(0, items.pop(idx))
            cfg.set("launcher", items)
            self.build_launcher()
            self._sync_dock_items()

    def _rename(self, idx: int, name: str):
        items = list(cfg.get("launcher") or [])
        if 0 <= idx < len(items):
            items[idx] = dict(items[idx], name=name)
            cfg.set("launcher", items)
            self.build_launcher()
            self._sync_dock_items()

    def add_paths(self, paths: list[str]) -> int:
        """批量添加拖放或选择的应用图标、快捷方式或文件夹。返回新增数量。"""
        items = list(cfg.get("launcher") or [])
        existing = {os.path.normcase(os.path.normpath(expand(str(it.get("path") or "")))) for it in items}
        added = 0
        for p in paths:
            if not p or not os.path.exists(p):
                continue
            norm = os.path.normcase(os.path.normpath(p))
            if norm in existing:
                continue
            items.append(make_launch_entry(p))
            existing.add(norm)
            added += 1
        if added:
            cfg.set("launcher", items)
            self.build_launcher()
            self._sync_dock_items()
        return added

    def _pick_app(self):
        if self.island:
            self.island.locks.add("dialog")
        try:
            paths, _ = QtWidgets.QFileDialog.getOpenFileNames(
                None, "选择应用或快捷方式", "", "应用与快捷方式 (*.exe *.lnk *.url *.bat *.cmd);;所有文件 (*.*)"
            )
        finally:
            if self.island:
                self.island.locks.discard("dialog")
        if paths:
            self.add_paths(paths)

    def _pick_folder(self):
        if self.island:
            self.island.locks.add("dialog")
        try:
            folder = QtWidgets.QFileDialog.getExistingDirectory(None, "选择文件夹")
        finally:
            if self.island:
                self.island.locks.discard("dialog")
        if folder:
            self.add_paths([folder])

    # ---------- 拖放 ----------
    @staticmethod
    def _local_paths(mime: QtCore.QMimeData) -> list[str]:
        if not mime or not mime.hasUrls():
            return []
        return [u.toLocalFile() for u in mime.urls() if u.isLocalFile() and u.toLocalFile()]

    def dragEnterEvent(self, e):
        if self._local_paths(e.mimeData()):
            e.acceptProposedAction()
            if not self._dropping:
                self._dropping = True
                self.update()
        else:
            e.ignore()

    def dragMoveEvent(self, e):
        if self._local_paths(e.mimeData()):
            e.acceptProposedAction()
        else:
            e.ignore()

    def dragLeaveEvent(self, e):
        if self._dropping:
            self._dropping = False
            self.update()

    def dropEvent(self, e):
        self._dropping = False
        self.update()
        paths = self._local_paths(e.mimeData())
        if paths:
            self.add_paths(paths)
            e.acceptProposedAction()
        else:
            e.ignore()

    def paintEvent(self, e):
        if not self._dropping:
            return
        p = painter(self)
        r = QtCore.QRectF(self.rect()).adjusted(2, 2, -2, -2)
        pen = QtGui.QPen(theme.on_color(), 2, Qt.PenStyle.DashLine)
        p.setPen(pen)
        fill = QtGui.QColor(theme.on_color())
        fill.setAlpha(28)
        p.setBrush(fill)
        p.drawRoundedRect(r, 16, 16)
        p.setFont(ui_font(13, W.DemiBold))
        p.setPen(theme.on_color())
        p.drawText(r, Qt.AlignmentFlag.AlignCenter, "松手添加到快速启动")
