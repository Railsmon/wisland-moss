#include <string>

// 原版 core/config.py DEFAULTS 的完整快照（由原版运行时导出），用于设置页「恢复本页默认值」
const char* wislandDefaultsJson() {
    static const std::string s = R"JSON({
  "island": {
    "edge": "top",
    "pos": 0.5,
    "screen": 0,
    "screen_name": "",
    "hidden_pages": [],
    "home_pins": [],
    "theme": "auto",
    "hide_fullscreen": false,
    "hover_expand_ms": 120,
    "collapse_delay_ms": 320,
    "exclude_from_capture": false,
    "glass_enabled": true,
    "glass_dynamic": true,
    "blur_fps": 8,
    "fps_active": 60,
    "fps_media": 30,
    "fps_idle": 24,
    "scale": 1.0,
    "shape": "capsule",
    "default_tab": "home",
    "expand_mode": "hover",
    "hover_anim": true,
    "pinned": false,
    "compact_view": "clock",
    "edge_strip": false,
    "auto_cycle_s": 30,
    "cycle_pet_s": 30,
    "cycle_info_s": 30,
    "compact_auto_cycle": true,
    "compact_cycle_items": [
      "clock",
      "pet"
    ],
    "compact_default_view": "clock",
    "compact_priority": [
      "notification",
      "camera",
      "subtitle",
      "media",
      "focus",
      "idle"
    ],
    "compact_notice_override": true,
    "compact_restore": "previous",
    "always_show_pet": false,
    "always_show_info": false,
    "passthrough": false,
    "hints": true,
    "show_time": true,
    "show_date": true,
    "show_weather": true,
    "show_wireless": true,
    "wireless_headset_first": true,
    "wireless_count": 3,
    "show_pc_battery": true,
    "show_pomodoro": true,
    "show_perf": false
  },
  "skin": {
    "glass_alpha": 255,
    "custom": {
      "base": "dark",
      "accent": "#3b82f6",
      "accent2": "",
      "gradient": true,
      "tint_alpha": 120
    }
  },
  "icon": {
    "size": 1.0,
    "style": "none",
    "glyphs": {}
  },
  "hotkeys": {
    "toggle": "Ctrl+Alt+I",
    "translate": "Ctrl+Alt+J",
    "clipboard": "Ctrl+Alt+V"
  },
  "media": {
    "auto_show": true,
    "lyrics": true,
    "lyrics_offset_ms": 0,
    "netease_log": true,
    "priority": [
      "cloudmusic",
      "bilibili",
      "chrome",
      "zen",
      "msedge",
      "firefox"
    ]
  },
  "camera": {
    "enabled": true,
    "show_in_compact": true,
    "notify_on_start": true,
    "show_app_name": false
  },
  "notify": {
    "dnd": false,
    "dnd_start": "",
    "dnd_end": "",
    "muted_apps": [],
    "merge": true,
    "merge_window_s": 4.0,
    "dedupe_window_s": 8.0,
    "toast_apps": {
      "QQ": {
        "name": "QQ",
        "kind": "qq"
      },
      "Tencent.QQ": {
        "name": "QQ",
        "kind": "qq"
      },
      "com.tencent.qq": {
        "name": "QQ",
        "kind": "qq"
      },
      "TIM": {
        "name": "TIM",
        "kind": "qq"
      },
      "ThunderbirdToast": {
        "name": "邮件",
        "kind": "mail"
      },
      "MailMaster": {
        "name": "邮箱大师",
        "kind": "mail"
      },
      "Netease.MailMaster": {
        "name": "邮箱大师",
        "kind": "mail"
      },
      "Foxmail": {
        "name": "Foxmail",
        "kind": "mail"
      },
      "Microsoft.Office.OUTLOOK": {
        "name": "Outlook",
        "kind": "mail"
      },
      "Weixin": {
        "name": "微信",
        "kind": "wechat"
      },
      "WeChat": {
        "name": "微信",
        "kind": "wechat"
      },
      "Tencent.WeChat": {
        "name": "微信",
        "kind": "wechat"
      }
    },
    "flash_processes": {
      "weixin.exe": {
        "name": "微信",
        "kind": "wechat"
      },
      "wechat.exe": {
        "name": "微信",
        "kind": "wechat"
      },
      "qq.exe": {
        "name": "QQ",
        "kind": "qq"
      },
      "qqnt.exe": {
        "name": "QQ",
        "kind": "qq"
      },
      "tim.exe": {
        "name": "QQ",
        "kind": "qq"
      },
      "thunderbird.exe": {
        "name": "邮件",
        "kind": "mail"
      },
      "mailmaster.exe": {
        "name": "邮箱大师",
        "kind": "mail"
      },
      "foxmail.exe": {
        "name": "Foxmail",
        "kind": "mail"
      }
    },
    "open": {
      "qq": "",
      "wechat": "",
      "mail": ""
    }
  },
  "stocks": {
    "watchlist": [
      "sh000001",
      "sz399001",
      "sz399006",
      "hk00700",
      "usAAPL",
      "usNVDA",
      "usQQQ"
    ],
    "interval": 5,
    "pct_alert": 3.0,
    "alerts": {},
    "alert_enabled": true
  },
  "weather": {
    "api_key": "",
    "city": "上海",
    "lat": null,
    "lon": null,
    "units": "metric",
    "lang": "zh_cn",
    "interval_min": 15,
    "cities": []
  },
  "brightness": {
    "twinkle": ""
  },
  "ui": {
    "onboarded": false,
    "settings_pos": null,
    "settings_theme": "follow"
  },
  "clash": {
    "config_dir": "%APPDATA%/io.github.clash-verge-rev.clash-verge-rev",
    "proxy_port": 7897,
    "app": ""
  },
  "translate": {
    "api_key": "",
    "base_url": "https://api.deepseek.com",
    "model": "",
    "models": [],
    "target_lang": "auto",
    "import_from": ""
  },
  "apps": {
    "restore_hotkey": {
      "weixin.exe": "Ctrl+Alt+W",
      "wechat.exe": "Ctrl+Alt+W",
      "qq.exe": "Ctrl+Alt+Z",
      "qqnt.exe": "Ctrl+Alt+Z",
      "tim.exe": "Ctrl+Alt+Z"
    }
  },
  "mail": {
    "interval_s": 120,
    "imap": [],
    "auto_copy_code": true
  },
  "live": {
    "models_dir": "models",
    "audio": {
      "source": "loopback",
      "device": "",
      "block_ms": 80
    },
    "vad": {
      "threshold": 0.4,
      "min_silence_ms": 350,
      "min_speech_ms": 200,
      "max_segment_s": 10
    },
    "asr": {
      "partial": true,
      "draft_mode": "rolling",
      "draft_interval_ms": 500,
      "draft_threads": 4,
      "final_engine": "haas",
      "final_threads": 6,
      "max_segment_s": 10,
      "context_prompt": false
    },
    "translate": {
      "enabled": true,
      "live": true,
      "live_min_interval_ms": 900,
      "live_min_new_chars": 4,
      "context_lines": 3
    },
    "segment": {
      "enabled": true,
      "pause_short_ms": 250,
      "pause_medium_ms": 400,
      "pause_long_ms": 500,
      "max_sentence_chars": 60,
      "max_buffer_chars": 180,
      "max_wait_ms": 3000
    },
    "overlay": {
      "enabled": true,
      "font_family": "Microsoft YaHei UI",
      "font_size": 30,
      "fill_color": "#FFFFFF",
      "outline_color": "#000000",
      "outline_width": 3,
      "show_jp": true,
      "smart_split": true,
      "click_through": false,
      "x": -1,
      "y": -1
    }
  },
  "learn": {
    "deck": "",
    "ankiconnect_url": "",
    "auto_sync": false,
    "screenshot": false,
    "player_title": "",
    "source": ""
  },
  "clipboard": {
    "max": 10
  },
  "todo": {
    "reminder": true,
    "lead_min": 10
  },
  "schedule": {
    "reminder": true,
    "lead_min": 10
  },
  "wireless": {
    "interval_s": 15,
    "low_alert": true,
    "low_pct": 20,
    "aliases": {},
    "hidden": [],
    "thresholds": {}
  },
  "focus": {
    "focus_min": 25,
    "break_min": 5,
    "sound": true,
    "dnd": true,
    "link_todo": true,
    "active_preset": 0,
    "presets": [
      {
        "name": "标准番茄",
        "focus": 25,
        "break": 5
      },
      {
        "name": "深度工作",
        "focus": 50,
        "break": 10
      },
      {
        "name": "短休息",
        "focus": 15,
        "break": 3
      },
      {
        "name": "长专注",
        "focus": 45,
        "break": 15
      }
    ]
  },
  "health": {
    "water_enabled": true,
    "water_interval_min": 45,
    "water_cup_ml": 250,
    "water_goal_ml": 2000,
    "sit_enabled": true,
    "sit_interval_min": 60,
    "start_hour": 9,
    "end_hour": 22,
    "lunch_quiet": true,
    "lunch_start": "12:00",
    "lunch_end": "13:30"
  },
  "launcher": [
    {
      "name": "文件资源管理器",
      "path": "C:/Windows/explorer.exe"
    }
  ],
  "dock": {
    "enabled": false,
    "edge": "bottom",
    "offset": 0.5,
    "edge_margin": 6,
    "z_mode": "normal",
    "always_on_top": false,
    "auto_hide": false,
    "bg_style": "glass",
    "bg_opacity": 72,
    "corner_radius": 16,
    "show_border": true,
    "icon_size": 46,
    "icon_gap": 14,
    "zoom_scale": 1.72,
    "show_reflection": true,
    "hover_label": true,
    "show_running_dot": true,
    "show_apps": true,
    "items": {
      "start": true,
      "recycle": true,
      "explorer": true,
      "control": true
    }
  },
  "usage": {
    "show_codex": true,
    "show_deepseek": true,
    "low_alert": true,
    "alert_threshold": 10,
    "providers": []
  }
})JSON";
    return s.c_str();
}

