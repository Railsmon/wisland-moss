# -*- coding: utf-8 -*-
"""配置：项目根目录下的 config.json，缺省值见 DEFAULTS。点号路径读写：cfg.get("weather.city")。"""
from __future__ import annotations

import copy
import json
import os
import threading
from pathlib import Path

from PySide6 import QtCore

ROOT = Path(__file__).resolve().parents[2]
CONFIG_PATH = ROOT / "config.json"
DATA_DIR = ROOT / "data"
DATA_DIR.mkdir(exist_ok=True)

DEFAULTS: dict = {
    "island": {
        "edge": "top",              # top / bottom / left / right
        "pos": 0.5,                 # 沿边位置 0..1
        "screen": 0,
        "screen_name": "",          # 拖动后记住显示器名称；兼容旧配置的序号
        "hidden_pages": [],         # 隐藏的导航页；关闭股票页也会停止行情和提醒
        "home_pins": [],   # 兼容保留的旧键：0.5.4 起不再使用，读取时安全忽略，不迁移不报错
        "theme": "auto",            # auto / light / dark
        "hide_fullscreen": False,      # True = 前台全屏（游戏/视频）时隐藏灵动岛
        "hover_expand_ms": 120,
        "collapse_delay_ms": 320,
        "exclude_from_capture": False,  # False = 灵动岛出现在截图 / 录屏里（取背景时只临时排除自己）
        "blur_fps": 8,
        "fps_active": 60,            # 展开 / 拖动 / 悬停时的动画帧率
        "fps_media": 30,             # 仅播放 / 字幕 / 提醒时的帧率（比活跃帧率省一半 CPU）
        "fps_idle": 24,              # 收起空闲时的动画帧率（20–30 更省电）
        "scale": 1.0,
        "shape": "capsule",         # capsule = 胶囊 / notch = 刘海（更方、贴近屏幕边）
        "default_tab": "home",
        "expand_mode": "hover",     # hover = 悬停展开 / always = 常驻展开 / never = 保持收起
        "hover_anim": True,         # 鼠标滑到收起态灵动岛上时的过渡动画（柔光高亮 + 轻微放大）
        "pinned": False,            # 旧版"保持展开"（兼容）
        "compact_view": "clock",    # 收起态视图：clock / pet / music（滚轮切换）
        "edge_strip": False,        # 收起时仅显示沿吸附边的 4 像素细条
        "auto_cycle_s": 30,         # 时间天气与小形象自动轮换的间隔（秒），0 = 不轮换
        "compact_auto_cycle": True, # 收起态是否自动轮播（关掉后固定显示默认展示内容）
        "compact_cycle_items": ["clock", "pet"],   # 允许轮播的收起态内容
        "compact_default_view": "clock",           # 默认展示：clock 常驻信息 / pet 小形象 / music 媒体
        "compact_priority": ["notification", "camera", "subtitle", "media", "focus", "idle"],  # 收起态内容优先级
        "compact_notice_override": True,           # 重要通知是否允许临时覆盖当前收起态内容
        "compact_restore": "previous",             # 临时通知结束后：previous 恢复之前内容 / default 回到默认内容
        "always_show_pet": False,   # 收起态总是显示小形象（表情）
        "always_show_info": False,  # 收起态总是显示时间/天气等信息
        "passthrough": False,       # 可穿透：鼠标穿过灵动岛，只响应右键（不影响展开 / 收起）
        "hints": True,              # 功能提示：双击切换 / 拖动 / 滚轮切页等操作时浮出说明气泡
        "show_time": True,
        "show_date": True,           # 收起态时间旁显示日期（如 12/04）
        "show_weather": True,
        "show_wireless": True,
        "wireless_headset_first": True,   # 收起态蓝牙耳机优先占位，不被键鼠挤掉
        "wireless_count": 3,              # 收起态最多显示几个无线设备电量（1-3，含蓝牙设备）
        "show_pc_battery": True,
        "show_pomodoro": True,
        "show_perf": False,          # 收起态显示 CPU / 内存占用
    },
    "skin": {
        # 自定义皮肤（island.theme = "custom" 时生效）
        # accent2 为空时由 accent 自动派生第二色；gradient = 是否用主色渐变
        "custom": {"base": "dark", "accent": "#3b82f6", "accent2": "", "gradient": True, "tint_alpha": 120},
    },
    "icon": {
        "size": 1.0,                # 导航图标缩放 0.8 ~ 1.3
        "style": "none",            # none = 无底 / circle = 圆形底块 / pill = 药丸底块
        "glyphs": {},               # 自定义图标：页面 key -> 码位，或 "img:文件名"（data\\icons 下的图片）
    },
    "hotkeys": {
        "toggle": "Ctrl+Alt+I",
        "translate": "Ctrl+Alt+J",
        "clipboard": "Ctrl+Alt+V",
    },
    "media": {
        "auto_show": True,           # 开始播放时收起态自动切到音乐（暂停 8 秒后切回）
        "lyrics": True,              # 收起态显示歌词（网易云优先，LRCLIB 回退）
        "netease_log": True,         # 读取网易云本地日志获得播放状态与进度（网易云默认不接入系统媒体控件）
        "priority": ["cloudmusic", "bilibili", "chrome", "zen", "msedge", "firefox"],
    },
    "camera": {
        "enabled": True,             # 摄像头使用提醒总开关（关闭仍会继续更新检测状态）
        "show_in_compact": True,     # 收起态持续显示摄像头活动标识
        "notify_on_start": True,     # 开始使用时弹出一次通知
        "show_app_name": True,       # 系统可靠提供应用身份时显示应用名
    },
    "notify": {
        "dnd": False,               # 免打扰：只记录不弹出提醒
        "dnd_start": "",            # 可选：定时免打扰开始（如 22:30），留空表示全天由 dnd 控制
        "dnd_end": "",
        "muted_apps": [],           # 不弹提醒的应用 kind，如 ["qq", "mail"]
        "merge": True,              # 同一应用同一会话的连续消息合并计数
        "merge_window_s": 4.0,
        "dedupe_window_s": 8.0,     # 跨渠道（toast/flash/文件）同一事件去重窗口
        # wpndatabase 中的 NotificationHandler.PrimaryId 前缀 -> 显示名 / 类型
        "toast_apps": {
            "QQ": {"name": "QQ", "kind": "qq"},
            "Tencent.QQ": {"name": "QQ", "kind": "qq"},
            "com.tencent.qq": {"name": "QQ", "kind": "qq"},
            "TIM": {"name": "TIM", "kind": "qq"},
            "ThunderbirdToast": {"name": "邮件", "kind": "mail"},
            "MailMaster": {"name": "邮箱大师", "kind": "mail"},
            "Netease.MailMaster": {"name": "邮箱大师", "kind": "mail"},
            "Foxmail": {"name": "Foxmail", "kind": "mail"},
            "Microsoft.Office.OUTLOOK": {"name": "Outlook", "kind": "mail"},
            "Weixin": {"name": "微信", "kind": "wechat"},
            "WeChat": {"name": "微信", "kind": "wechat"},
            "Tencent.WeChat": {"name": "微信", "kind": "wechat"},
        },
        # 任务栏闪烁（FlashWindow）的进程 -> 显示名 / 类型
        "flash_processes": {
            "weixin.exe": {"name": "微信", "kind": "wechat"},
            "wechat.exe": {"name": "微信", "kind": "wechat"},
            "qq.exe": {"name": "QQ", "kind": "qq"},
            "qqnt.exe": {"name": "QQ", "kind": "qq"},
            "tim.exe": {"name": "QQ", "kind": "qq"},
            "thunderbird.exe": {"name": "邮件", "kind": "mail"},
            "mailmaster.exe": {"name": "邮箱大师", "kind": "mail"},
            "foxmail.exe": {"name": "Foxmail", "kind": "mail"},
        },
        "open": {
            "qq": "",          # 例：C:/Program Files/Tencent/QQNT/QQ.exe
            "wechat": "",      # 例：C:/Program Files/Tencent/Weixin/Weixin.exe
            "mail": "",        # 例：C:/Program Files/Mozilla Thunderbird/thunderbird.exe
        },
    },
    "stocks": {
        # 自选（腾讯财经代码：sh/sz/bj + 6 位，hk + 5 位，us + 代码）；也可在股票页点 + 搜索添加、右键删除
        "watchlist": ["sh000001", "sz399001", "sz399006", "hk00700", "usAAPL", "usNVDA", "usQQQ"],
        "interval": 5,
        "pct_alert": 3.0,            # 涨跌幅绝对值超过它时提醒（每只每天每个方向一次）
        "alerts": {},                # {"sh688256": {"above": 1500, "below": 1200}}
    },
    "weather": {
        "api_key": "",         # 留空 = 使用 Open-Meteo（免费、无需 Key）；填 OpenWeather Key 则改用 OpenWeather
        "city": "上海",
        "lat": None,
        "lon": None,
        "units": "metric",
        "lang": "zh_cn",
        "interval_min": 15,
        "cities": [],          # [{"name": "上海", "lat": 31.23, "lon": 121.47}]，第一个显示在收起态
    },
    "brightness": {"twinkle": ""},   # 留空 = 直接用 DDC/CI / WMI（便携版 Twinkle 每次调用都会弹"安装中"）
    "ui": {
        "onboarded": False,         # 首次启动轻量向导是否已完成/跳过
        "settings_pos": None,
        "settings_theme": "follow",
        "settings_category": "all",
    },
    "clash": {
        "config_dir": "%APPDATA%/io.github.clash-verge-rev.clash-verge-rev",
        "proxy_port": 7897,
        "app": "",                   # clash-verge.exe 路径（「打开 Clash Verge」按钮用）
    },
    "translate": {
        "api_key": "",
        "base_url": "https://api.deepseek.com",
        "model": "",                  # 留空 = 设置页点「抓取」从接口里选；服务端兜底 deepseek-flash
        "models": [],                 # 「抓取」拿到的模型名，存下来供下拉选择
        "import_from": "",           # 可选：从另一个 JSON 配置的 translate.api_key 读取 Key
    },
    "apps": {
        # 托盘里的应用（窗口被隐藏）：发送应用自己的"显示窗口"热键让它恢复（微信 Ctrl+Alt+W，QQ Ctrl+Alt+Z）
        "restore_hotkey": {
            "weixin.exe": "Ctrl+Alt+W",
            "wechat.exe": "Ctrl+Alt+W",
            "qq.exe": "Ctrl+Alt+Z",
            "qqnt.exe": "Ctrl+Alt+Z",
            "tim.exe": "Ctrl+Alt+Z",
        },
    },
    "mail": {
        "interval_s": 120,
        # IMAP 账户（首次运行自动从 Thunderbird 读取服务器和用户名）；填入授权码 / 应用专用密码后才会检查
        "imap": [],
        "auto_copy_code": True,   # 识别到验证码邮件时自动复制并弹出
    },
    "live": {
        "models_dir": "models",     # parakeet-ja-0.6b-int8/ 与 silero_vad.onnx 所在目录
        "audio": {"source": "loopback", "device": "", "block_ms": 80},
        "vad": {"threshold": 0.4, "min_silence_ms": 350, "min_speech_ms": 200, "max_segment_s": 10},
        "asr": {"partial": True, "draft_mode": "rolling", "draft_interval_ms": 500, "draft_threads": 4,
                "final_engine": "parakeet", "final_threads": 6, "max_segment_s": 10, "context_prompt": False},
        "translate": {"enabled": True, "live": True, "live_min_interval_ms": 900, "live_min_new_chars": 4,
                      "context_lines": 3},
    },
    "learn": {
        "deck": "",                    # Anki 牌组；留空 = 用 Default
        "ankiconnect_url": "",        # 留空 = 本机 127.0.0.1:8765；AnkiConnect Android 填 手机IP:8765
        "auto_sync": False,           # 加词后 / 每 20 秒自动推送到 Anki（Anki 开着时）
        "screenshot": False,          # 加词时截取播放器画面作为卡片配图
        "player_title": "",           # 播放器窗口标题关键字（截图用），如 "Kazumi"
        "source": "",
    },
    "clipboard": {"max": 10},      # 只保留最近 10 条（置顶的不计）
    "todo": {
        "reminder": True,          # 待办到期提前提醒
        "lead_min": 10,            # 提前多少分钟提醒
    },
    "schedule": {
        "reminder": True,          # 日程提前提醒
        "lead_min": 10,
    },
    "wireless": {
        "interval_s": 15,
        "low_alert": True,
        "low_pct": 20,
        "aliases": {},       # 设备名/地址 -> 自定义显示名
        "hidden": [],        # 隐藏的设备名/地址
        "thresholds": {},    # 设备名/地址 -> 独立低电量阈值
    },
    "focus": {
        "focus_min": 25,
        "break_min": 5,
        "sound": True,
        "dnd": True,                # 专注期间开启通知免打扰
        "link_todo": True,          # 允许从待办直接开始专注 / 结束标记关联待办
        "active_preset": 0,
        # 最多 6 组；每组是一组“专注时长 / 休息时长”，名称仅用于切换和识别
        "presets": [
            {"name": "标准番茄", "focus": 25, "break": 5},
            {"name": "深度工作", "focus": 50, "break": 10},
            {"name": "短休息", "focus": 15, "break": 3},
            {"name": "长专注", "focus": 45, "break": 15},
        ],
    },
    "health": {
        "water_enabled": True,
        "water_interval_min": 45,
        "water_cup_ml": 250,
        "water_goal_ml": 2000,
        "sit_enabled": True,
        "sit_interval_min": 60,
        "start_hour": 9,
        "end_hour": 22,
        "lunch_quiet": True,
        "lunch_start": "12:00",
        "lunch_end": "13:30",
    },
    "launcher": [
        {"name": "文件资源管理器", "path": "C:/Windows/explorer.exe"},
    ],
    "dock": {
        "enabled": True,          # 独立 Dock 栏整体开关
        "edge": "bottom",         # bottom / left / right
        "offset": 0.5,            # 沿边位置 0..1
        "edge_margin": 6,         # 距屏幕边缘距离（px）
        "z_mode": "normal",       # normal = 普通窗口层级（不总在最前） / bottom = 贴桌面底层 / top = 始终置顶
        "always_on_top": False,   # 兼容项：默认不强行置于窗口最前
        "auto_hide": False,       # 鼠标离开后自动隐藏，靠近停靠边唤出
        "bg_style": "glass",      # glass / solid / pill / shelf / none
        "bg_opacity": 72,         # 背景透明度 0..100（0 = 全透明）
        "corner_radius": 16,      # 背景圆角 0..28
        "show_border": True,      # 底板描边高光
        "icon_size": 46,          # 图标尺寸（像素）
        "icon_gap": 14,           # 图标间距（像素）
        "zoom_scale": 1.72,       # 悬停放大倍数 1.0..2.2（1.0 = 关闭放大）
        "show_reflection": True,  # 图标镜像倒影
        "hover_label": True,      # 悬停显示名称标签
        "show_running_dot": True, # 显示已运行应用指示点
        "show_apps": True,        # 在 Dock 里显示「快速启动」中的应用
        "items": {
            "start": True,        # 开始菜单
            "recycle": True,      # 回收站
            "explorer": True,     # 资源管理器
            "control": True,      # 控制面板
        },
    },
}


def _merge(base: dict, over: dict) -> dict:
    out = copy.deepcopy(base)
    for k, v in (over or {}).items():
        if isinstance(v, dict) and isinstance(out.get(k), dict) and k not in ("alerts",):
            out[k] = _merge(out[k], v)
        else:
            out[k] = v
    return out


def expand(path: str) -> str:
    return os.path.expandvars(os.path.expanduser(str(path or "")))


class Config(QtCore.QObject):
    changed = QtCore.Signal()

    def __init__(self):
        super().__init__()
        self._lock = threading.RLock()
        self.data: dict = copy.deepcopy(DEFAULTS)
        self.load()

    def load(self):
        user = {}
        existed = CONFIG_PATH.exists()
        if existed:
            try:
                user = json.loads(CONFIG_PATH.read_text(encoding="utf-8"))
                if not isinstance(user, dict):
                    user = {}
            except Exception as e:  # noqa: BLE001
                print("config.json 解析失败，使用默认值：", e)
        user_ui = user.get("ui") if isinstance(user, dict) and isinstance(user.get("ui"), dict) else {}
        migrated = existed and "onboarded" not in user_ui
        with self._lock:
            self.data = _merge(DEFAULTS, user)
            # 兼容升级：老用户已有配置但没有 ui.onboarded 时视为已完成引导，不强制重新配置；
            # 只有真正没有配置文件的新安装才进入首次向导。必须在合并默认值前判断，否则默认 False 会掩盖旧配置。
            ui = self.data.setdefault("ui", {})
            if not isinstance(ui, dict):
                ui = {}
                self.data["ui"] = ui
            if migrated:
                ui["onboarded"] = True
            elif not existed:
                ui["onboarded"] = False
            # 旧版收起态视图与新增默认展示项同步（仅在旧配置缺少新键时）
            isl = self.data.setdefault("island", {})
            if isinstance(isl, dict):
                isl.setdefault("compact_default_view", isl.get("compact_view", "clock"))
                isl.setdefault("compact_auto_cycle", bool(int(isl.get("auto_cycle_s", 30) or 0) > 0))
                isl.setdefault("compact_cycle_items", ["clock", "pet"])
        if not existed or migrated:
            self.save()

    def save(self):
        with self._lock:
            text = json.dumps(self.data, ensure_ascii=False, indent=2)
        tmp = CONFIG_PATH.with_suffix(".tmp")
        tmp.write_text(text, encoding="utf-8")
        os.replace(tmp, CONFIG_PATH)

    def get(self, key: str, default=None):
        with self._lock:
            cur = self.data
            for part in key.split("."):
                if not isinstance(cur, dict) or part not in cur:
                    return default
                cur = cur[part]
            return cur

    def set(self, key: str, value, save: bool = True):
        with self._lock:
            parts = key.split(".")
            cur = self.data
            for part in parts[:-1]:
                cur = cur.setdefault(part, {})
            cur[parts[-1]] = value
        if save:
            self.save()


cfg = Config()
