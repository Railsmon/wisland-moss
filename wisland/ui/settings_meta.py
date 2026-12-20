# -*- coding: utf-8 -*-
"""设置中心信息架构：普通 / 高级 / 诊断分类，以及每页的说明、提示和可恢复的配置段。"""
from __future__ import annotations

TABS = {
    "general": {
        "category": "basic", "title": "通用", "order": 10,
        "desc": "启动、全屏与截图隐藏、全局快捷键和配置备份。日常选项都在这里。",
        "sections": [],
        "tips": {
            "hide_fullscreen": "全屏游戏或视频时自动隐藏灵动岛，健康提醒仍有效。",
        },
    },
    "appearance": {
        "category": "basic", "title": "外观", "order": 20,
        "desc": "皮肤、展开方式、穿透、毛玻璃开关与浓度、动画开关与省电采样。",
        "sections": [],
        "tips": {
            "glass_enabled": "开启后实时模糊身后画面，更通透美观；关闭改用轻量半透明底，不再后台截屏与模糊，更省性能。",
            "glass_dynamic": "关闭后只在展开 / 切页 / 换形状时采一帧背景，后台不再持续刷新，明显更省电。",
            "passthrough": "鼠标穿透收起态灵动岛；右键菜单仍可用来关闭穿透，展开态不受影响。",
            "blur_fps": "毛玻璃背景刷新帧率。越高越顺滑，但更耗电。",
            "collapse_delay_ms": "鼠标离开后等待多久再收起；调大可以避免误收起。",
        },
    },
    "position": {
        "category": "basic", "title": "位置", "order": 30,
        "desc": "选择显示器、停靠边和沿边位置。多屏幕坐标会按屏幕名称记住。",
        "sections": [],
        "tips": {
            "screen_name": "多显示器时优先按显示器名称定位，避免插拔屏幕后跑到副屏。",
        },
    },
    "pages": {
        "category": "basic", "title": "页面管理", "order": 40,
        "desc": "显示或隐藏导航页面，并调整导航顺序。隐藏股票页会停止行情轮询。",
        "sections": [],
        "tips": {"hidden_pages": "只影响导航入口，不会删除你的数据。"},
    },
    "dock": {
        "category": "basic", "title": "Dock 栏", "order": 50,
        "desc": "桌面 Dock 的层级、自动隐藏、图标大小和布局导入导出。",
        "sections": ["dock"],
        "tips": {
            "z_mode": "普通不置顶：被其他窗口自然遮挡；贴近桌面：位于普通窗口下方；始终置顶：总在最前。",
            "auto_hide": "鼠标离开后隐藏，靠近屏幕停靠边时自动呼出。",
            "zoom_scale": "悬停放大倍数，1.0× 等于关闭放大。高 DPI 下图标会按缩放比例换算。",
        },
    },
    "focus": {
        "category": "basic", "title": "专注与健康", "order": 60,
        "desc": "番茄钟预设、专注免打扰、喝水与久坐提醒。",
        "sections": ["focus", "health"],
        "tips": {
            "dnd": "专注期间暂时屏蔽通知弹出，结束后自动恢复。",
        },
    },
    "media_msg": {
        "category": "basic", "title": "消息与通知", "order": 70,
        "desc": "网易云日志读取、歌词来源，以及 QQ / 微信 / 邮件通知渠道和免打扰。",
        "sections": ["media", "notify"],
        "tips": {
            "netease_log": "读取网易云本地日志获得进度；不接入系统媒体控件的版本也能显示。",
        },
    },
    "camera": {
        "category": "basic", "title": "摄像头提醒", "order": 75,
        "desc": "摄像头开始使用时提醒并显示活动标识；只读取 Windows 使用记录，不采集画面。",
        "sections": ["camera"],
        "tips": {
            "notify_on_start": "仅在摄像头开始使用时提醒一次，停止使用不会重复打扰。",
            "show_in_compact": "使用期间收起态持续显示摄像头标识，直到确认停止使用。",
        },
    },
    "info": {
        "category": "basic", "title": "天气与股票", "order": 80,
        "desc": "天气城市、刷新间隔、OpenWeather Key 与股票自选。",
        "sections": ["weather", "stocks"],
        "tips": {
            "api_key": "留空会用免费的 Open-Meteo；填 OpenWeather Key 后改用 OpenWeather。",
        },
    },
    "todo_schedule": {
        "category": "basic", "title": "待办与日程", "order": 90,
        "desc": "待办到期提醒、日程提醒和关联行为。",
        "sections": ["todo", "schedule"],
        "tips": {"lead_min": "提前多少分钟开始提醒。"},
    },
    "wireless": {
        "category": "advanced", "title": "无线设备", "order": 110,
        "desc": "蓝牙耳机 / 键鼠电量扫描、别名与低电量阈值。",
        "sections": ["wireless"],
        "tips": {"interval_s": "扫描越频繁越耗电；一般 15 秒左右即可。"},
    },
    "perf": {
        "category": "advanced", "title": "性能", "order": 120,
        "desc": "性能面板刷新与收起态显示项。",
        "sections": ["island"],
        "tips": {"show_perf": "在收起态显示 CPU / 内存占用，会增加少量采样开销。"},
    },
    "trans_net": {
        "category": "advanced", "title": "翻译与代理", "order": 130,
        "desc": "DeepSeek 接口、实时字幕模型下载、悬浮字幕样式和系统代理设置。",
        "sections": ["translate", "live", "clash"],
        "tips": {
            "live_model": "实时字幕离线模型缺失时可以在这里检测并下载，约 630MB，支持断点续传和取消。",
            "overlay": "翻译时把字幕以置顶悬浮窗挂到所有窗口最前面（含全屏视频），可调字体、字号、字内颜色与字边框颜色；也可在悬浮字幕上直接拖动位置、右键锁定或隐藏。",
            "proxy": "需要代理访问翻译或模型下载时填写；不需要时留空跟随系统。",
        },
    },
    "ai_usage": {
        "category": "advanced", "title": "AI 额度", "order": 140,
        "desc": "用量统计和额度面板入口。",
        "sections": ["usage"],
        "tips": {},
    },
    "diagnostics": {
        "category": "dev", "title": "功能诊断", "order": 200,
        "desc": "查看主窗口、Dock、后台服务、网络、翻译、天气、扫描和关键数据文件状态；复制诊断信息不会包含密钥。",
        "sections": [],
        "tips": {},
    },
    "about": {
        "category": "dev", "title": "关于与更新", "order": 210,
        "desc": "版本、更新源、日志与重置入口。",
        "sections": ["updates"],
        "tips": {},
    },
}


# 按控件标题关键词挂悬停解释（不依赖具体页面布局，旧页面也能受益）
TIPS_BY_KEYWORD = [
    ("鼠标穿透", "开启后收起态鼠标会完全穿过灵动岛；右键菜单仍可关闭穿透，展开状态不受影响。"),
    ("穿透", "鼠标穿透仅作用于收起态；开启后右键图标仍可打开菜单关闭它。"),
    ("窗口层级", "普通：不置顶，被其他窗口遮挡；贴近桌面：位于普通窗口下方；始终置顶：总在最前。"),
    ("自动隐藏", "鼠标离开后自动隐藏，靠近停靠边时再次显示。"),
    ("玻璃", "所有皮肤通用：玻璃透明度越高越不透明；调到 0% 时完全透明，只保留内容，不再绘制底色、毛玻璃和边框。"),
    ("多屏幕", "按显示器名称记住位置，插拔显示器后尽量恢复原屏幕。"),
    ("显示器", "选择灵动岛停靠的显示器，可指定屏幕名称以保持多屏一致。"),
    ("Dock 自动隐藏", "Dock 的独立自动隐藏；灵动岛展开时会自动暂停，避免两个窗口互相争抢。"),
    ("实时字幕模型", "约 630MB 的离线识别模型；可检测缺失、查看下载进度、取消下载或失败后重试。"),
    ("系统代理", "需要代理访问翻译或模型下载时填写；留空跟随系统代理。"),
    ("免打扰", "开启后仍记录消息计数和历史，但不弹出提醒；专注期间也可临时启用。"),
    ("恢复默认", "只会重置当前页面对应的配置项，不影响其他页面和个人数据。"),
]