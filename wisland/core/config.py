# -*- coding: utf-8 -*-
"""配置：项目根目录下的 config.json，缺省值见 DEFAULTS。点号路径读写：cfg.get("weather.city")。"""
from __future__ import annotations

import copy
import json
import os
import re
import secrets
import shutil
import tempfile
import threading
import time
from pathlib import Path

from PySide6 import QtCore

from .redact import register_secret

ROOT = Path(__file__).resolve().parents[2]
CONFIG_PATH = ROOT / "config.json"
DATA_DIR = ROOT / "data"
DATA_DIR.mkdir(exist_ok=True)
BACKUP_DIR = DATA_DIR / "config_backups"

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
        "glass_enabled": True,          # 毛玻璃总开关：开启=实时模糊身后画面更像玻璃；关闭=轻量半透明底更省性能
        "glass_dynamic": True,          # 毛玻璃动态刷新：关闭后只在形状/页面变化时采样一次，静止时不刷新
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
        "glass_alpha": 255,          # 全局玻璃透明度 0..255（0 = 完全透明），所有皮肤共用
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
        "show_app_name": False,      # 已停用：不显示占用摄像头的应用名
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
        "alert_enabled": True,       # 自选股票提醒总开关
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
        # 实时字幕智能断句（句子级）：独立 SentenceSegmenter 状态机的阈值；缺省项自动兼容旧配置
        # 停顿分级基于「上一段语音结束 → 下一段语音开始」的实际静音；VAD 段切出时已自带约 350ms 尾部静音。
        "segment": {
            "enabled": True,             # 关闭则回退旧行为（每段 VAD/ASR 直接作为一句翻译）
            "pause_short_ms": 450,       # 低于此值：继续等待（强句末标点仍立即提交）
            "pause_medium_ms": 800,      # 短~中：只提交强标点；中~长：语法完整才提交
            "pause_long_ms": 1600,       # 达到此值：按语义边界提交当前整段未完成文本
            "max_sentence_chars": 60,    # 单句长度上限，超过时优先语义边界切出前缀、保留剩余
            "max_buffer_chars": 180,     # 未提交文本缓冲硬上限，超过时循环切出，绝不无限积累
            "max_wait_ms": 8000,         # 同一段缓存最长等待；到点提交（超长按语义切前缀）
        },
        # 实时字幕悬浮窗：翻译时把字幕挂在所有窗口最前面（置顶），样式可调；详见 ui/subtitle_overlay.py
        "overlay": {
            "enabled": True,
            "font_family": "Microsoft YaHei UI",
            "font_size": 30,              # 中文译文字号（逻辑像素）
            "fill_color": "#FFFFFF",      # 字内颜色
            "outline_color": "#000000",   # 字边框（描边）颜色
            "outline_width": 3,           # 描边粗细（像素，0 = 无描边）
            "show_jp": True,              # 同时显示日语原文
            "smart_split": True,          # 智能断句：按句读/语法边界成行、均衡折行
            "click_through": False,       # 锁定位置：鼠标穿透，不挡下方窗口点击
            "x": -1,                      # 悬浮字幕中心 X；-1 = 默认底部居中
            "y": -1,                      # 悬浮字幕底边 Y；-1 = 默认底部居中
        },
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


def diff_sections(old, new) -> set[str]:
    """比较两份配置快照，返回内容不同的顶层段名（island / weather / media ...）。

    配置重载时用它决定"该刷新谁"：只有真的变了的段才通知服务重读，
    免得改一个天气城市就把通知、摄像头、邮件全部重启一遍。
    """
    if not isinstance(old, dict) or not isinstance(new, dict):
        return set()
    keys = set(old) | set(new)
    return {k for k in keys if old.get(k) != new.get(k)}


class ConfigValidationError(ValueError):
    def __init__(self, errors: list[str]):
        self.errors = list(errors)
        preview = "；".join(self.errors[:6])
        more = f"（另有 {len(self.errors) - 6} 项）" if len(self.errors) > 6 else ""
        super().__init__(preview + more)


_CHOICES: dict[str, set] = {
    "island.edge": {"top", "bottom", "left", "right"},
    "island.theme": {"auto", "light", "dark", "custom"},
    "island.shape": {"capsule", "notch"},
    "island.expand_mode": {"hover", "always", "never"},
    "island.compact_view": {"clock", "pet", "music"},
    "island.compact_default_view": {"clock", "pet", "music"},
    "island.compact_restore": {"previous", "default"},
    "icon.style": {"none", "circle", "pill"},
    "dock.edge": {"bottom", "left", "right"},
    "dock.z_mode": {"normal", "bottom", "top"},
    "dock.bg_style": {"glass", "solid", "pill", "shelf", "none"},
}

_RANGES: dict[str, tuple[float, float]] = {
    "island.pos": (0.0, 1.0),
    "island.screen": (0, 32),
    "island.hover_expand_ms": (0, 5000),
    "island.collapse_delay_ms": (0, 5000),
    "island.blur_fps": (1, 60),
    "island.fps_active": (5, 144),
    "island.fps_media": (5, 120),
    "island.fps_idle": (5, 60),
    "island.scale": (0.5, 2.0),
    "island.auto_cycle_s": (0, 3600),
    "island.wireless_count": (1, 3),
    "icon.size": (0.8, 1.3),
    "notify.merge_window_s": (0.5, 60.0),
    "notify.dedupe_window_s": (0.5, 120.0),
    "stocks.interval": (1, 300),
    "stocks.pct_alert": (0.0, 50.0),
    "weather.lat": (-90.0, 90.0),
    "weather.lon": (-180.0, 180.0),
    "weather.interval_min": (1, 1440),
    "clash.proxy_port": (1, 65535),
    "mail.interval_s": (5, 86400),
    "clipboard.max": (1, 200),
    "todo.lead_min": (0, 1440),
    "schedule.lead_min": (0, 1440),
    "wireless.interval_s": (5, 600),
    "wireless.low_pct": (1, 99),
    "focus.focus_min": (1, 180),
    "focus.break_min": (1, 60),
    "focus.active_preset": (0, 5),
    "health.water_interval_min": (1, 720),
    "health.water_cup_ml": (10, 2000),
    "health.water_goal_ml": (100, 10000),
    "health.sit_interval_min": (1, 720),
    "health.start_hour": (0, 23),
    "health.end_hour": (0, 23),
    "dock.offset": (0.0, 1.0),
    "dock.edge_margin": (0, 200),
    "dock.bg_opacity": (0, 100),
    "dock.corner_radius": (0, 28),
    "dock.icon_size": (20, 96),
    "dock.icon_gap": (0, 64),
    "dock.zoom_scale": (1.0, 2.2),
    "live.audio.block_ms": (20, 1000),
    "live.overlay.font_size": (10, 120),
    "live.overlay.outline_width": (0, 16),
    "live.vad.threshold": (0.01, 1.0),
    "live.vad.min_silence_ms": (100, 5000),
    "live.vad.min_speech_ms": (50, 2000),
    "live.vad.max_segment_s": (1, 60),
    "live.asr.draft_interval_ms": (100, 5000),
    "live.asr.draft_threads": (1, 32),
    "live.asr.final_threads": (1, 32),
    "live.asr.max_segment_s": (1, 60),
    "live.translate.live_min_interval_ms": (200, 10000),
    "live.translate.live_min_new_chars": (1, 50),
    "live.translate.context_lines": (0, 10),
    "live.segment.pause_short_ms": (100, 1500),
    "live.segment.pause_medium_ms": (200, 3000),
    "live.segment.pause_long_ms": (500, 8000),
    "live.segment.max_sentence_chars": (20, 160),
    "live.segment.max_buffer_chars": (60, 500),
    "live.segment.max_wait_ms": (1500, 30000),
}

_STR_LISTS = {
    "island.hidden_pages", "island.home_pins", "island.compact_cycle_items",
    "island.compact_priority", "media.priority", "notify.muted_apps",
    "stocks.watchlist", "translate.models", "wireless.hidden",
}

_HOTKEY_RE = re.compile(r"^[A-Za-z0-9+\s]{1,64}$")
_TIME_RE = re.compile(r"^([01]\d|2[0-3]):[0-5]\d$")


def _is_num(v) -> bool:
    return isinstance(v, (int, float)) and not isinstance(v, bool)


def _valid_hotkey(s: str) -> bool:
    if not isinstance(s, str) or not _HOTKEY_RE.match(s.strip()):
        return False
    parts = [x.strip().lower() for x in s.split("+") if x.strip()]
    if not parts:
        return False
    mods = {"alt", "ctrl", "control", "shift", "win"}
    key_ok = False
    for x in parts:
        if x in mods:
            continue
        if len(x) == 1 and x.isalnum():
            key_ok = True
        elif x == "space":
            key_ok = True
        elif re.fullmatch(r"f([1-9]|1[0-9]|2[0-4])", x):
            key_ok = True
        else:
            return False
    return key_ok


def _check_constraints(path: str, val, errors: list[str]):
    """对已通过类型检查的值做范围/枚举校验；不合法时记录错误并返回默认值。"""
    marker = len(errors)
    default = _default_at(path)
    if path in _CHOICES and val not in _CHOICES[path]:
        errors.append(f"{path} 取值无效（允许：{', '.join(sorted(_CHOICES[path]))}）")
    elif path in _RANGES and _is_num(val):
        lo, hi = _RANGES[path]
        if not (lo <= val <= hi):
            errors.append(f"{path} 超出允许范围 [{lo:g}, {hi:g}]")
    elif path in ("weather.units",) and val not in ("metric", "standard", "imperial"):
        errors.append("weather.units 只能是 metric / standard / imperial")
    elif path == "translate.base_url" and val and not re.match(r"^https?://", val, re.I):
        errors.append("translate.base_url 必须是 http:// 或 https:// 开头的地址")
    elif path in ("notify.dnd_start", "notify.dnd_end", "health.lunch_start", "health.lunch_end"):
        if val and not _TIME_RE.match(val):
            errors.append(f"{path} 时间格式应为 HH:MM")
    elif path.startswith("hotkeys.") and val and not _valid_hotkey(val):
        errors.append(f"{path} 快捷键格式无效")
    if len(errors) > marker:
        return copy.deepcopy(default), False
    return val, True


_UNSET = object()


def _default_at(path: str):
    cur = DEFAULTS
    for part in path.split("."):
        if isinstance(cur, dict) and part in cur:
            cur = cur[part]
        else:
            return _UNSET
    return cur


def _sanitize_list(path: str, val, default, errors: list[str]):
    if not isinstance(val, list):
        errors.append(f"{path} 应为数组")
        return copy.deepcopy(default)
    if len(val) > 400:
        errors.append(f"{path} 条目过多（最多 400 条）")
        return copy.deepcopy(default)
    if path == "launcher":
        out = []
        for i, item in enumerate(val):
            p = f"launcher[{i}]"
            if not isinstance(item, dict):
                errors.append(f"{p} 应为对象")
                continue
            name, src = item.get("name"), item.get("path")
            if not isinstance(name, str) or len(name) > 120:
                errors.append(f"{p}.name 应为不超过 120 字的文本")
                continue
            if not isinstance(src, str) or not src.strip() or len(src) > 4096:
                errors.append(f"{p}.path 应为有效的路径文本")
                continue
            entry = dict(item)
            entry["name"], entry["path"] = name, src
            out.append(entry)
        return out
    if path == "focus.presets":
        if not val:
            errors.append("focus.presets 至少需要保留 1 组专注预设")
            return copy.deepcopy(default)
        if len(val) > 6:
            errors.append("focus.presets 最多 6 组")
            return copy.deepcopy(default)
        out = []
        for i, item in enumerate(val):
            p = f"focus.presets[{i}]"
            if not isinstance(item, dict):
                errors.append(f"{p} 应为对象")
                continue
            name = item.get("name", f"预设 {i + 1}")
            if not isinstance(name, str) or len(name) > 40:
                errors.append(f"{p}.name 应为不超过 40 字的文本")
                continue
            fm, bm = item.get("focus"), item.get("break")
            if not isinstance(fm, int) or isinstance(fm, bool) or not (1 <= fm <= 180):
                errors.append(f"{p}.focus 应为 1~180 的整数")
                continue
            if not isinstance(bm, int) or isinstance(bm, bool) or not (1 <= bm <= 60):
                errors.append(f"{p}.break 应为 1~60 的整数")
                continue
            entry = dict(item)
            entry.update(name=name, focus=fm, **{"break": bm})
            out.append(entry)
        return out
    if path == "weather.cities":
        if len(val) > 50:
            errors.append("weather.cities 最多 50 个城市")
            return copy.deepcopy(default)
        out = []
        for i, item in enumerate(val):
            p = f"weather.cities[{i}]"
            if not isinstance(item, dict):
                errors.append(f"{p} 应为对象")
                continue
            name, lat, lon = item.get("name"), item.get("lat"), item.get("lon")
            if not isinstance(name, str) or not name.strip() or len(name) > 80:
                errors.append(f"{p}.name 应为城市名称")
                continue
            if not _is_num(lat) or not (-90 <= lat <= 90):
                errors.append(f"{p}.lat 超出范围 [-90, 90]")
                continue
            if not _is_num(lon) or not (-180 <= lon <= 180):
                errors.append(f"{p}.lon 超出范围 [-180, 180]")
                continue
            entry = dict(item)
            entry.update(name=name, lat=lat, lon=lon)
            out.append(entry)
        return out
    if path == "mail.imap":
        if len(val) > 20:
            errors.append("mail.imap 最多 20 个账户")
            return copy.deepcopy(default)
        out = []
        for i, item in enumerate(val):
            p = f"mail.imap[{i}]"
            if not isinstance(item, dict):
                errors.append(f"{p} 应为对象")
                continue
            host = item.get("host", "")
            port = item.get("port", 993)
            user = item.get("user", "")
            pwd = item.get("password", "")
            enabled = item.get("enabled", True)
            if not isinstance(host, str) or len(host) > 255:
                errors.append(f"{p}.host 应为服务器地址")
                continue
            if not isinstance(port, int) or isinstance(port, bool) or not (1 <= port <= 65535):
                errors.append(f"{p}.port 应为 1~65535 的整数")
                continue
            if not isinstance(user, str) or len(user) > 255:
                errors.append(f"{p}.user 应为邮箱账号文本")
                continue
            if not isinstance(pwd, str) or len(pwd) > 512:
                errors.append(f"{p}.password 应为不超过 512 字的文本")
                continue
            if not isinstance(enabled, bool):
                errors.append(f"{p}.enabled 应为布尔值")
                continue
            entry = dict(item)
            entry.update(host=host, port=port, user=user, password=pwd, enabled=enabled)
            out.append(entry)
        return out
    if path in _STR_LISTS:
        out = []
        for i, item in enumerate(val):
            if not isinstance(item, str) or len(item) > 256:
                errors.append(f"{path}[{i}] 应为不超过 256 字的文本")
                continue
            if path == "island.compact_cycle_items" and item not in ("clock", "pet", "music"):
                errors.append(f"{path}[{i}] 只能是 clock / pet / music")
                continue
            out.append(item)
        return out
    # 其他默认是列表：只允许基础类型元素
    out = []
    for i, item in enumerate(val):
        if isinstance(item, (dict, list)):
            errors.append(f"{path}[{i}] 格式不受支持")
            continue
        if default and not isinstance(item, type(default[0])):
            errors.append(f"{path}[{i}] 类型应为 {type(default[0]).__name__}")
            continue
        out.append(item)
    return out


def _sanitize_dict_map(path: str, val, errors: list[str]):
    out = {}
    for key, item in val.items():
        p = f"{path}.{key}"
        if not isinstance(key, str) or len(key) > 128:
            errors.append(f"{path} 含有非法键名")
            continue
        if path in ("icon.glyphs",):
            if not isinstance(item, str) or len(item) > 512:
                errors.append(f"{p} 应为图标文本")
                continue
        elif path in ("notify.toast_apps", "notify.flash_processes"):
            if not isinstance(item, dict):
                errors.append(f"{p} 应为对象（包含 name / kind）")
                continue
            nm, kd = item.get("name"), item.get("kind")
            if not isinstance(nm, str) or not nm or len(nm) > 60 or not isinstance(kd, str) or not kd or len(kd) > 40:
                errors.append(f"{p} 需要有效的 name / kind 文本")
                continue
            entry = dict(item)
            entry["name"], entry["kind"] = nm, kd
            out[key] = entry
            continue
        elif path in ("notify.open", "wireless.aliases"):
            if not isinstance(item, str) or len(item) > 4096:
                errors.append(f"{p} 应为文本")
                continue
        elif path == "wireless.thresholds":
            if not _is_num(item) or not (1 <= item <= 100):
                errors.append(f"{p} 应为 1~100 的数字")
                continue
        elif path == "apps.restore_hotkey":
            if not isinstance(item, str) or (item and not _valid_hotkey(item)):
                errors.append(f"{p} 快捷键格式无效")
                continue
        elif path == "dock.items":
            if not isinstance(item, bool):
                errors.append(f"{p} 应为布尔值")
                continue
        elif path == "stocks.alerts":
            if not isinstance(item, dict):
                errors.append(f"{p} 应为对象（包含 above / below）")
                continue
            entry = dict(item)
            for bound in ("above", "below"):
                v = entry.get(bound)
                if v is not None and (not _is_num(v) or not (0 < v <= 1e9)):
                    errors.append(f"{p}.{bound} 应为正数或 null")
                    break
            else:
                out[key] = entry
                continue
            continue
        out[key] = item
    return out


_MAP_PATHS = {
    "icon.glyphs", "notify.toast_apps", "notify.flash_processes", "notify.open",
    "wireless.aliases", "wireless.thresholds", "apps.restore_hotkey", "dock.items",
    "stocks.alerts",
}


def _sanitize_value(path: str, val, default, errors: list[str]):
    """按 DEFAULTS 结构校验并返回安全值；非法项回退默认值并记录中文错误路径。"""
    if path in ("ui.settings_pos",):
        if val is None:
            return None
        if (isinstance(val, list) and len(val) == 2 and all(_is_num(x) for x in val)):
            return [val[0], val[1]]
        errors.append("ui.settings_pos 应为 null 或 [x, y] 两个数字")
        return copy.deepcopy(default)
    if path in ("weather.lat", "weather.lon"):
        if val is None:
            return None
        if not _is_num(val):
            errors.append(f"{path} 应为数字或 null")
            return copy.deepcopy(default)
        return _check_constraints(path, float(val), errors)[0]

    if isinstance(default, bool):
        if not isinstance(val, bool):
            errors.append(f"{path} 应为布尔值（true/false）")
            return copy.deepcopy(default)
        return val
    if isinstance(default, int) and not isinstance(default, bool):
        if not isinstance(val, int) or isinstance(val, bool):
            errors.append(f"{path} 应为整数")
            return copy.deepcopy(default)
        return _check_constraints(path, val, errors)[0]
    if isinstance(default, float):
        if not _is_num(val):
            errors.append(f"{path} 应为数字")
            return copy.deepcopy(default)
        return _check_constraints(path, float(val), errors)[0]
    if isinstance(default, str):
        if not isinstance(val, str) or len(val) > 4096:
            errors.append(f"{path} 应为文本（不超过 4096 字）")
            return copy.deepcopy(default)
        return _check_constraints(path, val, errors)[0]
    if isinstance(default, list):
        return _sanitize_list(path, val, default, errors)
    if isinstance(default, dict):
        if not isinstance(val, dict):
            errors.append(f"{path} 应为对象")
            return copy.deepcopy(default)
        if path in _MAP_PATHS:
            return _sanitize_dict_map(path, val, errors)
        out = copy.deepcopy(default)
        for k in list(default.keys()):
            if k not in val:
                continue
            out[k] = _sanitize_value(f"{path}.{k}" if path else k, val[k], default[k], errors)
        # 保留旧版/未来的未知键，避免跨版本同步配置时丢失数据；它们不会影响已知配置读取
        for k, v in val.items():
            if k not in default:
                out[k] = copy.deepcopy(v)
        return out
    # 默认值为 None 且没有专门处理的字段：拒绝非 null
    if val is not None:
        errors.append(f"{path} 应为 null")
        return None
    return None


def validate_and_merge(raw: dict) -> dict:
    """严格校验导入的配置；非法时抛出 ConfigValidationError，合法时与默认值安全合并。"""
    if not isinstance(raw, dict):
        raise ConfigValidationError(["根节点必须是 JSON 对象（{}）"])
    errors: list[str] = []
    # 根节点同样只接受 DEFAULTS 中存在的已知段（未知段保留，兼容新旧版本附加字段）
    out = copy.deepcopy(DEFAULTS)
    for k, dv in DEFAULTS.items():
        if k in raw:
            out[k] = _sanitize_value(k, raw[k], dv, errors)
    for k, v in raw.items():
        if k not in DEFAULTS:
            out[k] = copy.deepcopy(v)
    # 约束依赖字段
    presets = out.get("focus", {}).get("presets") or []
    ap = out.get("focus", {}).get("active_preset", 0)
    if presets and not (0 <= int(ap) < len(presets)):
        errors.append(f"focus.active_preset 超出范围（当前预设共 {len(presets)} 组）")
    if errors:
        raise ConfigValidationError(errors)
    return out


def _sanitize_for_load(raw: dict) -> tuple[dict, list[str]]:
    """启动加载用：逐项保留合法配置，非法项回退默认值并返回错误列表（不抛异常）。"""
    errors: list[str] = []
    out = copy.deepcopy(DEFAULTS)
    for k, dv in DEFAULTS.items():
        if k in raw:
            out[k] = _sanitize_value(k, raw[k], dv, errors)
        else:
            out[k] = copy.deepcopy(dv)
    for k, v in raw.items():
        if k not in DEFAULTS:
            out[k] = copy.deepcopy(v)
    presets = out.get("focus", {}).get("presets") or []
    ap = out.get("focus", {}).get("active_preset", 0)
    if presets and not (0 <= int(ap) < len(presets)):
        errors.append("focus.active_preset 超出范围，已回退为 0")
        out["focus"]["active_preset"] = 0
    return out, errors


def _register_config_secrets(data: dict) -> None:
    try:
        for v in (
            data.get("translate", {}).get("api_key"),
            data.get("weather", {}).get("api_key"),
        ):
            if v:
                register_secret(v)
        for acct in data.get("mail", {}).get("imap") or []:
            if isinstance(acct, dict) and acct.get("password"):
                register_secret(acct["password"])
    except Exception:  # noqa: BLE001
        pass


def _unique_backup_path(tag: str) -> Path:
    """原子占位一个备份文件名：用 O_EXCL 创建，天然随机后缀，不会和别的线程撞名。"""
    BACKUP_DIR.mkdir(parents=True, exist_ok=True)
    safe_tag = re.sub(r"[^A-Za-z0-9_-]+", "-", str(tag or "backup"))[:24] or "backup"
    ts = time.strftime("%Y%m%d-%H%M%S")
    for _ in range(200):
        p = BACKUP_DIR / f"config-{safe_tag}-{ts}-{secrets.token_hex(3)}.json"
        try:
            fd = os.open(str(p), os.O_CREAT | os.O_EXCL | os.O_WRONLY)
        except FileExistsError:
            continue
        os.close(fd)
        return p
    raise OSError("无法分配备份文件名（备份目录内同名文件过多）")


def _prune_backups(keep: int = 12) -> None:
    try:
        files = sorted(BACKUP_DIR.glob("config-*.json"), key=lambda q: q.stat().st_mtime, reverse=True)
        for old in files[keep:]:
            try:
                old.unlink()
            except OSError:
                pass
    except OSError:
        pass


class Config(QtCore.QObject):
    changed = QtCore.Signal()

    def __init__(self):
        super().__init__()
        self._lock = threading.RLock()
        self._version = 0        # 内容版本：只有数据真的变了才 +1（供服务按需刷新、后台线程判断快照新旧）
        self.data: dict = copy.deepcopy(DEFAULTS)
        self.load()

    # ---------- 版本与快照（A2） ----------
    def version(self) -> int:
        with self._lock:
            return self._version

    def snapshot(self) -> tuple[int, dict]:
        """返回 (版本号, 数据深拷贝)：后台线程拿它判断"我处理的是不是最新配置"，
        也避免在多线程里直接读正在被改写的 dict。"""
        with self._lock:
            return self._version, copy.deepcopy(self.data)

    def changed_since(self, version: int) -> bool:
        with self._lock:
            return self._version != version

    def _bump(self) -> int:
        """内部使用：调用方必须已持锁。"""
        self._version += 1
        return self._version

    def load(self):
        user = {}
        existed = CONFIG_PATH.exists()
        parse_error = False
        # 读盘与“替换内存”必须在同一把锁里：否则读盘之后另一个线程 save() 写入的新值
        # 会被这份旧快照覆盖回内存（并发 save + reload_cfg 时会丢配置）。
        with self._lock:
            prev = self.data
            if existed:
                try:
                    raw = json.loads(CONFIG_PATH.read_text(encoding="utf-8"))
                    if isinstance(raw, dict):
                        user = raw
                    else:
                        parse_error = True
                except Exception as e:  # noqa: BLE001
                    parse_error = True
                    print("config.json 解析失败，使用默认值：", type(e).__name__, getattr(e, "lineno", ""))
            user_ui = user.get("ui") if isinstance(user, dict) and isinstance(user.get("ui"), dict) else {}
            migrated = existed and not parse_error and "onboarded" not in user_ui
            safe_data, errors = _sanitize_for_load(user)
            if existed and (parse_error or errors):
                # 保留一份原始配置副本（脱敏日志只报告数量与字段名）；不覆盖用户原文件
                try:
                    self._backup_raw_file("invalid")
                except Exception:  # noqa: BLE001
                    pass
                if errors:
                    print(f"config.json 有 {len(errors)} 项格式/范围异常，已回退默认值：", "；".join(errors[:6]))
            self.data = safe_data
            # 兼容升级：老用户已有配置但没有 ui.onboarded 时视为已完成引导，不强制重新配置；
            # 只有真正没有配置文件的新安装才进入首次向导。必须在合并默认值前判断，否则默认 False 会掩盖旧配置。
            ui = self.data.setdefault("ui", {})
            if not isinstance(ui, dict):
                ui = {}
                self.data["ui"] = ui
            if parse_error:
                ui["onboarded"] = True if existed else False
            elif migrated:
                ui["onboarded"] = True
            elif not existed:
                ui["onboarded"] = False
            # 旧版收起态视图与新增默认展示项同步（仅在旧配置缺少新键时）
            isl = self.data.setdefault("island", {})
            if isinstance(isl, dict):
                isl.setdefault("compact_default_view", isl.get("compact_view", "clock"))
                isl.setdefault("compact_auto_cycle", bool(int(isl.get("auto_cycle_s", 30) or 0) > 0))
                isl.setdefault("compact_cycle_items", ["clock", "pet"])
            _register_config_secrets(self.data)
            if self.data != prev:
                self._bump()            # 只有内容真的变了才升版本：重载时据此判断要不要刷新服务
        # 配置异常/解析失败时不要自动回写，保留用户磁盘上的原始文件（已另存副本）；
        # 仅在全新安装或旧配置补迁移键时写回默认值。
        if not existed or (migrated and not parse_error and not errors):
            self.save()

    def _backup_raw_file(self, tag: str = "backup") -> Path:
        """把当前磁盘上的 config.json 原样复制到 data/config_backups，绝不复用文件名。"""
        if not CONFIG_PATH.exists():
            raise FileNotFoundError(str(CONFIG_PATH))
        dest = _unique_backup_path(tag)
        try:
            shutil.copy2(CONFIG_PATH, dest)
        except Exception:
            dest.unlink(missing_ok=True)
            raise
        _prune_backups()
        return dest

    def backup(self, tag: str = "backup") -> Path:
        """导出/导入前备份当前生效配置。

        整个动作都在配置锁内完成：否则“取快照 -> 写 config.json”之间另一个线程的 save()
        会被这份旧快照覆盖回去（第一轮备份功能的回归缺陷）。
        """
        with self._lock:
            dest = _unique_backup_path(tag)
            text = json.dumps(self.data, ensure_ascii=False, indent=2)
            try:
                self._atomic_write(CONFIG_PATH, text)
                # 备份文件本身也走“唯一临时文件 + 原子替换”，避免多线程写同一个 .tmp
                self._atomic_write(dest, text)
            except Exception:
                dest.unlink(missing_ok=True)
                raise
            _register_config_secrets(self.data)
        _prune_backups()
        return dest

    @staticmethod
    def _atomic_write(target: Path, text: str) -> None:
        """在目标同目录写唯一临时文件，fsync 后原子替换；失败时清理临时文件并保留原文件。

        Windows 上 os.replace 会被杀毒软件/索引服务短暂占用文件拖成 WinError 5/32，
        这里做几次短退避重试，而不是把异常直接抛给调用方。
        """
        target.parent.mkdir(parents=True, exist_ok=True)
        tmp_name = None
        try:
            with tempfile.NamedTemporaryFile(
                    "w", encoding="utf-8", newline="\n", dir=str(target.parent),
                    prefix=f".{target.stem}.", suffix=".tmp", delete=False) as f:
                tmp_name = f.name
                f.write(text)
                f.flush()
                os.fsync(f.fileno())
            last: OSError | None = None
            for attempt in range(5):
                try:
                    os.replace(tmp_name, target)
                    tmp_name = None
                    return
                except OSError as exc:
                    last = exc
                    if getattr(exc, "winerror", None) not in (5, 32):
                        raise
                    time.sleep(0.03 * (attempt + 1))
            if last is not None:
                raise last
        finally:
            if tmp_name:
                try:
                    os.unlink(tmp_name)
                except OSError:
                    pass

    def save(self):
        # 序列化 + 唯一临时文件 + fsync + 原子替换全部在锁内串行执行：
        # 多线程同时 cfg.set 不会互相覆盖 .tmp，也不会因中途失败破坏原 config.json。
        with self._lock:
            text = json.dumps(self.data, ensure_ascii=False, indent=2)
            self._atomic_write(CONFIG_PATH, text)
            _register_config_secrets(self.data)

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
                nxt = cur.get(part)
                if not isinstance(nxt, dict):
                    nxt = {}
                    cur[part] = nxt
                cur = nxt
            old = cur.get(parts[-1], _UNSET)
            if old is not _UNSET and old == value:
                return                      # 值没变：不写盘、不升版本，避免无意义的刷新
            cur[parts[-1]] = value
            self._bump()
            if parts[0] in ("translate", "weather", "mail") and parts[-1] in ("api_key", "password"):
                register_secret(value)
        if save:
            self.save()

    def apply_validated(self, merged: dict) -> None:
        """导入配置：替换内存并落盘；保存失败时回滚内存，确保不破坏当前配置。"""
        with self._lock:
            old = self.data
            self.data = copy.deepcopy(merged)
            try:
                text = json.dumps(self.data, ensure_ascii=False, indent=2)
                self._atomic_write(CONFIG_PATH, text)
            except Exception:
                self.data = old
                raise
            self._bump()
            _register_config_secrets(self.data)


cfg = Config()
