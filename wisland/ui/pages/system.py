# -*- coding: utf-8 -*-
"""控制中心（音量 / 亮度 / WiFi / 蓝牙 / Clash Verge）、窗口切换、性能监控。"""
from __future__ import annotations

from PySide6 import QtCore, QtGui, QtWidgets

from ...core.bg import run_bg
from ..anim import clamp
from ..theme import UI_FONT, G, W, icon_font, theme, ui_font
from ..widgets import (Card, Hoverable, IconButton, Label, MixerChip, PillButton, ScrollArea, Segmented, Slider,
                        Sparkline, SplitTile, Themed, Tile, fmt_bytes, hbox, painter, vbox)
from .base import Page
from .radios import SUB_H, BtSubView, MixerSubView, WifiSubView

_NL_SUBKEY = (
    r"Software\Microsoft\Windows\CurrentVersion\CloudStore\Store\DefaultAccount\Current"
    r"\default$windows.data.bluelightreduction.bluelightreductionstate"
    r"\windows.data.bluelightreduction.bluelightreductionstate"
)


def _night_light_get() -> bool:
    try:
        import winreg
        with winreg.OpenKey(winreg.HKEY_CURRENT_USER, _NL_SUBKEY) as k:
            data, _ = winreg.QueryValueEx(k, "Data")
        return len(data) > 18 and data[18] == 0x15
    except Exception:  # noqa: BLE001
        return False


def _night_light_toggle() -> bool:
    try:
        import winreg
        with winreg.OpenKey(winreg.HKEY_CURRENT_USER, _NL_SUBKEY, 0, winreg.KEY_READ | winreg.KEY_WRITE) as k:
            data, typ = winreg.QueryValueEx(k, "Data")
            b = bytearray(data)
            if len(b) < 25:
                return False
            on = b[18] == 0x15
            if on:
                new_b = b[:18] + b[20:]
                new_b[18] = 0x13
            else:
                new_b = b[:18] + bytearray([0x15, 0x00]) + b[18:]
                new_b[18] = 0x15
            for i in range(10, 15):
                if i < len(new_b):
                    new_b[i] = (new_b[i] + 1) & 0xFF
                    if new_b[i] != 0:
                        break
            winreg.SetValueEx(k, "Data", 0, typ, bytes(new_b))
        return True
    except Exception:  # noqa: BLE001
        return False


def _hdr_primary_target():
    import ctypes
    from ctypes import wintypes
    u32 = ctypes.WinDLL("user32", use_last_error=True)

    class _LUID(ctypes.Structure):
        _fields_ = [("LowPart", wintypes.DWORD), ("HighPart", wintypes.LONG)]

    class _HEADER(ctypes.Structure):
        _fields_ = [("type", wintypes.UINT), ("size", wintypes.UINT), ("adapterId", _LUID), ("id", wintypes.UINT)]

    class _PATH_SRC(ctypes.Structure):
        _fields_ = [("adapterId", _LUID), ("id", wintypes.UINT), ("modeInfoIdx", wintypes.UINT), ("statusFlags", wintypes.UINT)]

    class _PATH_TGT(ctypes.Structure):
        _fields_ = [("adapterId", _LUID), ("id", wintypes.UINT), ("modeInfoIdx", wintypes.UINT),
                    ("outputTechnology", wintypes.UINT), ("rotation", wintypes.UINT), ("scaling", wintypes.UINT),
                    ("refreshNum", wintypes.UINT), ("refreshDen", wintypes.UINT), ("scanLineOrdering", wintypes.UINT),
                    ("targetAvailable", wintypes.BOOL), ("statusFlags", wintypes.UINT)]

    class _PATH(ctypes.Structure):
        _fields_ = [("sourceInfo", _PATH_SRC), ("targetInfo", _PATH_TGT), ("flags", wintypes.DWORD)]

    n_paths = wintypes.UINT(0)
    n_modes = wintypes.UINT(0)
    if u32.GetDisplayConfigBufferSizes(2, ctypes.byref(n_paths), ctypes.byref(n_modes)) != 0 or not n_paths.value:
        return None, None, None
    paths = (_PATH * n_paths.value)()
    modes = (ctypes.c_byte * (64 * max(1, n_modes.value)))()
    if u32.QueryDisplayConfig(2, ctypes.byref(n_paths), paths, ctypes.byref(n_modes), modes, None) != 0:
        return None, None, None
    return u32, paths[0].targetInfo.adapterId, paths[0].targetInfo.id


def _hdr_get() -> tuple[bool, bool]:
    try:
        import ctypes
        from ctypes import wintypes

        class _LUID(ctypes.Structure):
            _fields_ = [("LowPart", wintypes.DWORD), ("HighPart", wintypes.LONG)]

        class _INFO(ctypes.Structure):
            _fields_ = [("type", wintypes.UINT), ("size", wintypes.UINT), ("adapterId", _LUID),
                        ("id", wintypes.UINT), ("value", wintypes.UINT), ("colorEncoding", wintypes.UINT),
                        ("bitsPerColorChannel", wintypes.UINT)]

        u32, aid, tid = _hdr_primary_target()
        if not u32:
            return False, False
        info = _INFO(9, ctypes.sizeof(_INFO), _LUID(aid.LowPart, aid.HighPart), tid, 0, 0, 0)
        if u32.DisplayConfigGetDeviceInfo(ctypes.byref(info)) != 0:
            return False, False
        supported = bool(info.value & 0x1)
        enabled = bool(info.value & 0x2)
        return supported, enabled
    except Exception:  # noqa: BLE001
        return False, False


def _hdr_set(enable: bool) -> bool:
    try:
        import ctypes
        from ctypes import wintypes

        class _LUID(ctypes.Structure):
            _fields_ = [("LowPart", wintypes.DWORD), ("HighPart", wintypes.LONG)]

        class _SET(ctypes.Structure):
            _fields_ = [("type", wintypes.UINT), ("size", wintypes.UINT), ("adapterId", _LUID),
                        ("id", wintypes.UINT), ("enableAdvancedColor", wintypes.UINT)]

        u32, aid, tid = _hdr_primary_target()
        if not u32:
            return False
        st = _SET(10, ctypes.sizeof(_SET), _LUID(aid.LowPart, aid.HighPart), tid, 1 if enable else 0)
        return u32.DisplayConfigSetDeviceInfo(ctypes.byref(st)) == 0
    except Exception:  # noqa: BLE001
        return False


def _audio_devices(flow: int) -> tuple[list[tuple[str, str]], str]:
    """枚举音频输出(flow=0)或输入(flow=1)设备，返回 ([(id, name), ...], default_id)。"""
    try:
        from comtypes import CLSCTX_ALL
        from pycaw.pycaw import AudioUtilities
        enum = AudioUtilities.GetDeviceEnumerator()
        cur_id = ""
        try:
            cur_id = enum.GetDefaultAudioEndpoint(flow, 1).GetId()
        except Exception:  # noqa: BLE001
            pass
        col = enum.EnumAudioEndpoints(flow, 1)  # DEVICE_STATE_ACTIVE = 1
        cnt = col.GetCount()
        out = []
        for i in range(cnt):
            dev = col.Item(i)
            did = dev.GetId()
            name = did
            try:
                from pycaw.pycaw import AudioUtilities as _AU
                # 用 pycaw CreateDevice 包装读取友好名称
                wdev = _AU.CreateDevice(dev)
                if wdev and wdev.FriendlyName:
                    name = wdev.FriendlyName
            except Exception:  # noqa: BLE001
                pass
            out.append((did, name))
        return out, cur_id
    except Exception:  # noqa: BLE001
        return [], ""


def _set_default_audio(dev_id: str) -> bool:
    """通过 Windows IPolicyConfig 切换默认音频输入/输出设备。"""
    try:
        import ctypes
        from comtypes import CLSCTX_ALL, CoCreateInstance, GUID, IUnknown, COMMETHOD

        class IPolicyConfig(IUnknown):
            _iid_ = GUID("{f8679f50-850a-41cf-9c72-430f290290c8}")
            _methods_ = [
                COMMETHOD([], ctypes.HRESULT, "GetMixFormat"),
                COMMETHOD([], ctypes.HRESULT, "GetDeviceFormat"),
                COMMETHOD([], ctypes.HRESULT, "ResetDeviceFormat"),
                COMMETHOD([], ctypes.HRESULT, "SetDeviceFormat"),
                COMMETHOD([], ctypes.HRESULT, "GetProcessingPeriod"),
                COMMETHOD([], ctypes.HRESULT, "SetProcessingPeriod"),
                COMMETHOD([], ctypes.HRESULT, "GetShareMode"),
                COMMETHOD([], ctypes.HRESULT, "SetShareMode"),
                COMMETHOD([], ctypes.HRESULT, "GetPropertyValue"),
                COMMETHOD([], ctypes.HRESULT, "SetPropertyValue"),
                COMMETHOD([], ctypes.HRESULT, "SetDefaultEndpoint",
                          (["in"], ctypes.c_wchar_p, "wszDeviceId"),
                          (["in"], ctypes.c_uint, "eRole")),
                COMMETHOD([], ctypes.HRESULT, "SetEndpointVisibility"),
            ]

        clsid = GUID("{870af99c-171d-4f9e-af0d-e63df40c2bc9}")
        pc = CoCreateInstance(clsid, interface=IPolicyConfig, clsctx=CLSCTX_ALL)
        for role in (0, 1, 2):  # eConsole, eMultimedia, eCommunications
            pc.SetDefaultEndpoint(dev_id, role)
        return True
    except Exception:  # noqa: BLE001
        return False

Qt = QtCore.Qt
MODES = [("rule", "规则"), ("global", "全局"), ("direct", "直连")]


def short_node(name: str) -> str:
    """"JMS-1411881@c51s2.xxx:443" -> "c51s2"（@ 后面 5 个字符）。"""
    if "@" in name:
        return name.split("@", 1)[1][:5]
    return name


def _close_on_outside_click(m: QtWidgets.QMenu):
    """灵动岛不抢焦点，Qt 的"点外面关闭菜单"不会触发；这里轮询鼠标键，点到菜单外就关闭。"""
    import ctypes
    u32 = ctypes.WinDLL("user32")
    st = {"armed": False}
    t = QtCore.QTimer(m)
    t.setInterval(25)

    def down() -> bool:
        return any(u32.GetAsyncKeyState(k) & 0x8000 for k in (0x01, 0x02, 0x04))

    def tick():
        if not m.isVisible():
            t.stop()
            return
        if not st["armed"]:
            st["armed"] = not down()          # 先等打开菜单的那次按键松开
            return
        if down():
            pos = QtGui.QCursor.pos()
            menus = [w for w in QtWidgets.QApplication.topLevelWidgets()
                     if isinstance(w, QtWidgets.QMenu) and w.isVisible()]
            if not any(w.geometry().contains(pos) for w in menus):
                m.close()
                t.stop()
    t.timeout.connect(tick)
    m.aboutToShow.connect(lambda: (st.update(armed=False), t.start()))
    m.aboutToHide.connect(t.stop)


def styled_menu(parent=None) -> QtWidgets.QMenu:
    m = QtWidgets.QMenu(parent)
    _close_on_outside_click(m)
    m.setAttribute(Qt.WidgetAttribute.WA_TranslucentBackground)
    m.setWindowFlag(Qt.WindowType.FramelessWindowHint)
    m.setWindowFlag(Qt.WindowType.NoDropShadowWindowHint)
    bg, fg, sel = theme.menu_qss()
    m.setStyleSheet(
        f"QMenu{{background:{bg};border-radius:14px;padding:6px;color:{fg};font-family:'{UI_FONT}';font-size:13px}}"
        f"QMenu::item{{padding:6px 22px 6px 14px;border-radius:9px}}"
        f"QMenu::item:selected{{background:{sel}}}"
        f"QMenu::item:disabled{{color:gray}}"
        "QMenu::separator{height:6px;background:transparent}"
        "QMenu::indicator{width:0}")
    return m


class ControlsPage(Page):
    key, glyph, title, height = "ctl", G.SLIDERS, "控制", 180

    def __init__(self, ctx):
        super().__init__(ctx)
        self.vol = Slider(G.VOLUME)
        self.bri = Slider(G.SUN)
        self.vol.moved.connect(self._set_vol)
        self.vol.icon_clicked.connect(lambda: ctx.audio.toggle_mute())
        self.mixer_btn = MixerChip()
        self.mixer_btn.clicked.connect(lambda: self._open_sub("mixer"))
        self.bri.moved.connect(lambda v: ctx.brightness.set(None, round(v * 100)))
        self.out_btn = PillButton("输出设备", G.VOLUME, height=26)
        self.in_btn = PillButton("输入设备", "\uE720", height=26)
        self.out_btn.setMaximumWidth(130)
        self.in_btn.setMaximumWidth(130)
        # 允许被压窄并省略文字：左列只有 220px，不能因为设备名长就把右侧磁贴挤出岛外
        self.out_btn.min_w = self.in_btn.min_w = 62
        self._audio_cur = {0: "", 1: ""}
        self._audio_names = {0: {}, 1: {}}
        self.out_btn.clicked.connect(lambda: self._audio_menu(0, self.out_btn))
        self.in_btn.clicked.connect(lambda: self._audio_menu(1, self.in_btn))
        self.wifi = SplitTile(G.WIFI, "WLAN")
        self.bt = SplitTile(G.BT, "蓝牙")
        self.proxy = Tile(G.GLOBE, "系统代理")
        self.tun = Tile(G.BOLT, "TUN 模式")
        self.night = Tile("\uE708", "护眼模式")
        self.hdr = Tile(G.SUN, "HDR")
        self._radio = {}
        self._clash = {}
        self._base_h = self.height
        # 左半磁贴切换开关，右半 ">" 打开页内子页面（Windows 11 快捷设置风格）
        self.wifi.clicked.connect(lambda: self._toggle("wifi"))
        self.wifi.more_clicked.connect(lambda: self._open_sub("wifi"))
        self.bt.clicked.connect(lambda: self._toggle("bt"))
        self.bt.more_clicked.connect(lambda: self._open_sub("bt"))
        self.proxy.clicked.connect(lambda: ctx.clash.set_sysproxy(not self._clash.get("sysproxy")))
        self.tun.clicked.connect(lambda: ctx.clash.set_tun(not self._clash.get("tun")))
        self.night.clicked.connect(self._toggle_night)
        self.hdr.clicked.connect(self._toggle_hdr)
        grid = QtWidgets.QGridLayout()
        grid.setSpacing(8)
        for i, t in enumerate((self.wifi, self.bt, self.proxy, self.tun, self.night, self.hdr)):
            grid.addWidget(t, i // 2, i % 2)

        # Clash 卡片
        self.card = Card(radius=18)
        self.mode = Segmented([n for _, n in MODES])
        self.mode.setFixedWidth(128)
        self.mode.changed.connect(lambda i: ctx.clash.set_mode(MODES[i][0]))
        self.node = PillButton("节点", G.GLOBE, height=28)
        self.node.clicked.connect(self._node_menu)
        self.node.setMaximumWidth(190)
        self.node.min_w = 58          # 节点名很长时省略，不要把左列撑到把右侧磁贴挤出去
        self.speed = Label("", 11.5, level=2, num=True)
        self.clash_state = Label("Clash Verge", 13, W.DemiBold)
        openv = IconButton(G.OPEN, 28, 12, "打开 Clash Verge")
        openv.clicked.connect(lambda: ctx.clash.open_app())
        self.card.setLayout(vbox(hbox(self.clash_state, None, self.speed, openv, spacing=6),
                                 hbox(self.mode, None, self.node, spacing=8), spacing=6, margins=(14, 10, 10, 10)))
        left = vbox(hbox(self.vol, self.mixer_btn, spacing=6),
                    hbox(self.out_btn, self.in_btn, spacing=6), self.bri, self.card, None, spacing=8)
        for w in (self.card, self.proxy, self.tun):
            w.hide()
        gw = QtWidgets.QWidget()
        gw.setLayout(grid)
        gw.setFixedWidth(286)
        main = QtWidgets.QWidget()
        main.setLayout(hbox((left, 1), vbox(None, gw, None), spacing=10))
        self._main = main
        # 主视图 / 蓝牙 / WLAN / 音量合成器子页面 在同一页内切换，岛高度跟着变
        self.views = QtWidgets.QStackedWidget()
        self.bt_sub = BtSubView(ctx)
        self.wifi_sub = WifiSubView(ctx)
        self.mixer_sub = MixerSubView(ctx)
        self.views.addWidget(main)
        self.views.addWidget(self.bt_sub)
        self.views.addWidget(self.wifi_sub)
        self.views.addWidget(self.mixer_sub)
        self.bt_sub.back.connect(self._close_sub)
        self.wifi_sub.back.connect(self._close_sub)
        self.mixer_sub.back.connect(self._close_sub)
        self.setLayout(vbox((self.views, 1), spacing=0))

    def _refresh_display_toggles(self):
        nl = _night_light_get()
        self.night.set_state(bool(nl), "已开启" if nl else "已关闭", True)
        sup, on = _hdr_get()
        self.hdr.set_state(bool(on), ("已开启" if on else "已关闭") if sup else "不支持", sup)

    def _audio_menu(self, flow: int, btn: PillButton):
        devs, cur_id = _audio_devices(flow)
        self._audio_cur[flow] = cur_id
        self._audio_names[flow] = {did: name for did, name in devs}
        self._refresh_audio_btn(flow)
        m = styled_menu(self)
        if not devs:
            m.addAction("未检测到可用设备").setEnabled(False)
        else:
            for did, name in devs:
                act = m.addAction(("✓ " if did == cur_id else "   ") + name)
                act.triggered.connect(lambda _=False, i=did, n=name: self._switch_audio(flow, i, n))
        m.exec(btn.mapToGlobal(QtCore.QPoint(0, btn.height() + 4)))

    def _refresh_audio_btn(self, flow: int):
        name = self._audio_names.get(flow, {}).get(self._audio_cur.get(flow, ""), "")
        short = name if len(name) <= 12 else name[:11] + "…"
        btn = self.out_btn if flow == 0 else self.in_btn
        label = "输出" if flow == 0 else "输入"
        btn.set_text(f"{label} · {short}" if short else ("输出设备" if flow == 0 else "输入设备"))

    def _switch_audio(self, flow: int, dev_id: str, name: str):
        ok = _set_default_audio(dev_id)
        if ok:
            self._audio_cur[flow] = dev_id
            self._refresh_audio_btn(flow)
        if self.island:
            if ok:
                self.island.activity({
                    "glyph": G.VOLUME if flow == 0 else "\uE720",
                    "title": "已切换输出设备" if flow == 0 else "已切换输入设备",
                    "sub": name,
                }, 2.6)
            else:
                self.island.activity({
                    "glyph": G.GEAR, "title": "切换没有生效",
                    "sub": "请到 设置 → 系统 → 声音 里手动选择",
                }, 3.2)

    def _toggle_night(self):
        if not _night_light_toggle():
            import os
            os.startfile("ms-settings:nightlight")  # noqa: S606
            if self.island:
                self.island.collapse()
            return
        self._refresh_display_toggles()

    def _toggle_hdr(self):
        sup, on = _hdr_get()
        if not sup or not _hdr_set(not on):
            import os
            os.startfile("ms-settings:display")  # noqa: S606
            if self.island:
                self.island.collapse()
            return
        self._refresh_display_toggles()

    def _sync_base_height(self):
        """Clash 卡片出现后左列会变高：把主视图高度同步给岛，否则卡片底部会被裁掉。"""
        lay = self._main.layout()
        if lay is not None:
            lay.activate()
        need = max(180, self._main.minimumSizeHint().height())
        if need != self._base_h:
            self._base_h = need
            if self.views.currentIndex() == 0:
                self.set_height(self._base_h)

    def _open_sub(self, kind: str):
        """点磁贴右半的 ">" 或音量条右侧按钮：在页内打开蓝牙 / WLAN / 音量合成器子页面，并把岛撑高。"""
        view = {"bt": self.bt_sub, "wifi": self.wifi_sub, "mixer": self.mixer_sub}[kind]
        self.views.setCurrentWidget(view)
        if hasattr(view, "set_radio"):
            view.set_radio(self._radio)
        view.on_open()
        self.set_height(SUB_H)

    def _close_sub(self):
        if self.views.currentIndex() == 0:
            return
        cur = self.views.currentWidget()
        if hasattr(cur, "on_close"):
            cur.on_close()
        self.views.setCurrentIndex(0)
        self.set_height(self._base_h)

    def _toggle(self, kind: str):
        """可用就切换开关；检测不到（台式机没蓝牙 / 驱动不支持）时打开对应的系统设置页。"""
        import os
        if not self._radio.get(f"{kind}_available", False):
            os.startfile("ms-settings:" + ("bluetooth" if kind == "bt" else "network-wifi"))  # noqa: S606
            if self.island:
                self.island.collapse()
            return
        if kind == "bt":
            self.ctx.radio.set_bluetooth(not self._radio.get("bt_on"))
        else:
            self.ctx.radio.set_wifi(not self._radio.get("wifi_on"))

    def _set_vol(self, v: float):
        a = self.ctx.audio
        a.set_volume(v)
        if v > 0.001 and a.muted():
            a.set_muted(False)          # 调大音量时顺便取消静音（否则看起来"没反应"）

    # --- 数据 ---
    def set_volume(self, v: float, muted: bool):
        self.vol.glyph = G.MUTE if muted else (G.VOLUME_LOW if v < 0.34 else G.VOLUME)
        self.vol.label = "静音" if muted else ""
        self.vol.set_value(v)

    def set_brightness(self, mons: list):
        if not mons:
            self.bri.label = "不支持"
            self.bri.update()
            return
        vals = [m.get("brightness") for m in mons if m.get("brightness") is not None]
        if vals:
            self.bri.label = ""
            self.bri.set_value(sum(vals) / len(vals) / 100)

    def set_radio(self, d: dict):
        self._radio = d
        self.wifi.set_state(bool(d.get("wifi_on")),
                            (d.get("wifi_ssid") or ("已开启" if d.get("wifi_on") else "已关闭"))
                            + (f" · {d['wifi_signal']}%" if d.get("wifi_signal") and d.get("wifi_ssid") else ""),
                            d.get("wifi_available", True))
        bt_ok = d.get("bt_available", True)
        self.bt.set_state(bool(d.get("bt_on")),
                          ("已开启" if d.get("bt_on") else "已关闭") if bt_ok else "未检测到 · 点击打开设置", bt_ok)
        self.bt_sub.set_radio(d)
        self.wifi_sub.set_radio(d)

    def set_clash(self, d: dict):
        prev_ok = getattr(self, "_clash_ok", None)
        self._clash = d
        ok = d.get("ok")
        # 只有检测到 Clash Verge 在运行时才显示代理相关的卡片和磁贴（没装的用户看不到无用的面板）
        for w in (self.card, self.proxy, self.tun):
            w.setVisible(bool(ok))
        self.proxy.set_state(bool(d.get("sysproxy")), "127.0.0.1" if d.get("sysproxy") else "已关闭")
        self.tun.set_state(bool(d.get("tun")), "已开启" if d.get("tun") else "已关闭", bool(ok))
        if ok:
            self.clash_state.setText("Clash Verge")
            self.speed.setText(f"↑ {fmt_bytes(d.get('up', 0), True)}   ↓ {fmt_bytes(d.get('down', 0), True)}")
            keys = [k for k, _ in MODES]
            if d.get("mode") in keys:
                self.mode.set_index(keys.index(d["mode"]))
            delay = d.get("delay")
            node = short_node(d.get("node") or "—")
            self.node.set_text(f"{node}" + (f"  {delay}ms" if delay else ""))
        else:
            self.clash_state.setText("Clash 未运行")
            self.speed.setText(d.get("error") or "")
            self.node.set_text("—")
        if ok != prev_ok:
            self._clash_ok = ok
            self._sync_base_height()
            # 卡片刚 setVisible 时布局还没重新计算，下一拍再同步一次
            QtCore.QTimer.singleShot(0, self._sync_base_height)

    def _node_menu(self):
        d = self._clash
        nodes = d.get("nodes") or []
        if not nodes:
            return
        m = styled_menu(self)
        group = d.get("group")
        for n in nodes[:60]:
            a = m.addAction(("✓  " if n == d.get("node") else "    ") + short_node(n) + ("" if "@" not in n else f"    {n.split('@')[0]}"))
            a.triggered.connect(lambda _=False, n=n: self.ctx.clash.select(group, n))
        m.addSeparator()
        t = m.addAction("    测试当前节点延迟")
        t.triggered.connect(lambda: self.ctx.clash.test_delay(d.get("node"), lambda ms: self.node.set_text(
            f"{short_node(d.get('node') or '')}  {ms}ms" if ms else f"{short_node(d.get('node') or '')}  超时")))
        if self.island:
            self.island.locks.add("menu")
            m.aboutToHide.connect(lambda: self.island.locks.discard("menu"))
        m.popup(QtGui.QCursor.pos())

    def on_show(self):
        super().on_show()
        self._refresh_display_toggles()
        self.ctx.brightness.refresh()
        self.ctx.radio.refresh()
        self._sync_base_height()

    def on_hide(self):
        super().on_hide()
        self._close_sub()


# ======================================================================== 窗口切换
class WinCard(Hoverable):
    closed = QtCore.Signal()

    def __init__(self, info: dict, parent=None):
        super().__init__(parent)
        self.info = info
        img = info.get("icon")
        self.pm = QtGui.QPixmap.fromImage(img) if isinstance(img, QtGui.QImage) and not img.isNull() else None
        self.setFixedHeight(54)
        self.setToolTip(f"{info.get('title')}\n{info.get('exe')}")

    def mouseReleaseEvent(self, e):
        if e.button() == Qt.MouseButton.MiddleButton or (
                e.button() == Qt.MouseButton.LeftButton and self._close_rect().contains(e.position())):
            self.closed.emit()
            return
        super().mouseReleaseEvent(e)

    def _close_rect(self):
        return QtCore.QRectF(self.width() - 26, 6, 20, 20)

    def paintEvent(self, e):
        p = painter(self)
        r = QtCore.QRectF(self.rect()).adjusted(1, 1, -1, -1)
        s = self.press_scale()
        p.translate(r.center())
        p.scale(s, s)
        p.translate(-r.center())
        p.setPen(Qt.PenStyle.NoPen)
        p.setBrush(theme.card(1.0 + 0.7 * self._hover.x) if not self.info.get("active") else theme.active_pill())
        p.drawRoundedRect(r, 14, 14)
        ir = QtCore.QRectF(r.x() + 10, r.center().y() - 14, 28, 28)
        if self.pm is not None:
            p.drawPixmap(ir.toRect(), self.pm)
        else:
            p.setFont(icon_font(18))
            p.setPen(theme.text(0.8))
            p.drawText(ir, Qt.AlignmentFlag.AlignCenter, G.APPS)
        tx = ir.right() + 9
        tw = r.right() - tx - (26 if self._hover.x > 0.3 else 8)
        p.setFont(ui_font(12.5, W.Medium))
        p.setPen(theme.text())
        fm = QtGui.QFontMetrics(p.font())
        p.drawText(QtCore.QRectF(tx, r.y() + 8, tw, 20), Qt.AlignmentFlag.AlignVCenter,
                   fm.elidedText(self.info.get("title", ""), Qt.TextElideMode.ElideRight, int(tw)))
        p.setFont(ui_font(10.5))
        p.setPen(theme.text3())
        p.drawText(QtCore.QRectF(tx, r.y() + 27, tw, 18), Qt.AlignmentFlag.AlignVCenter,
                   (self.info.get("exe") or "").removesuffix(".exe"))
        if self._hover.x > 0.05:
            cr = self._close_rect()
            c = theme.text(0.55 * self._hover.x)
            p.setFont(icon_font(10))
            p.setPen(c)
            p.drawText(cr, Qt.AlignmentFlag.AlignCenter, G.CLOSE)


class TasksPage(Page):
    key, glyph, title, height = "tasks", G.WINDOWS, "窗口", 300

    def __init__(self, ctx):
        super().__init__(ctx)
        self.sc = ScrollArea()
        self.grid = QtWidgets.QGridLayout(self.sc.inner)
        self.grid.setContentsMargins(0, 0, 4, 0)
        self.grid.setSpacing(8)
        self.count = Label("", 12, level=3)
        self.setLayout(vbox(hbox(Label("点击切换 · 中键或 × 关闭", 12, level=2), None, self.count), (self.sc, 1), spacing=8))
        self.timer = QtCore.QTimer(self, interval=2000, timeout=self.refresh)
        self._sig = None

    def refresh(self):
        wins = self.ctx.windows.list_windows()
        sig = tuple((w["hwnd"], w["title"], w.get("active")) for w in wins)
        if sig == self._sig:
            return
        self._sig = sig
        while self.grid.count():
            it = self.grid.takeAt(0)
            if it.widget():
                it.widget().deleteLater()
        cols = 3
        for i, w in enumerate(wins):
            c = WinCard(w)
            c.clicked.connect(lambda h=w["hwnd"]: self._activate(h))
            c.closed.connect(lambda h=w["hwnd"]: self._close(h))
            self.grid.addWidget(c, i // cols, i % cols)
        for k in range(cols):
            self.grid.setColumnStretch(k, 1)
        self.grid.setRowStretch(len(wins) // cols + 1, 1)
        self.count.setText(f"{len(wins)} 个窗口")
        rows = (len(wins) + cols - 1) // cols
        self.set_height(int(clamp(30 + rows * 62, 120, 330)))

    def _activate(self, hwnd):
        if self.island:
            self.island.collapse()
        QtCore.QTimer.singleShot(60, lambda: self.ctx.windows.activate(hwnd))

    def _close(self, hwnd):
        self.ctx.windows.close(hwnd)
        QtCore.QTimer.singleShot(400, self.refresh)

    def on_show(self):
        super().on_show()
        self._sig = None
        self.refresh()
        self.timer.start()

    def on_hide(self):
        super().on_hide()
        self.timer.stop()

