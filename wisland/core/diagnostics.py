# -*- coding: utf-8 -*-
"""功能状态诊断：只读收集运行状态，绝不输出 API Key、账号密码、邮件验证码等敏感内容。"""
from __future__ import annotations

import threading
import time
from pathlib import Path

from . import netstate
from .config import CONFIG_PATH, DATA_DIR, cfg

try:
    from PySide6 import QtCore
except Exception:  # noqa: BLE001
    QtCore = None

_STATE_ADVICE = {
    netstate.IDLE: "尚未请求；触发一次刷新即可。",
    netstate.LOADING: "请求进行中，稍候刷新。",
    netstate.OK: "运行正常。",
    netstate.NETWORK: "检查网络连接后重试。",
    netstate.SERVICE: "外部服务异常或额度不足，稍后重试或检查配置。",
    netstate.TIMEOUT: "请求超时，检查网络或代理后重试。",
    netstate.STALE: "正在使用上次成功的数据；检查网络后刷新。",
    netstate.CONFIG: "检查设置中的 Key / 地址 / 模型名是否填写正确。",
}


def _fmt_time(ts) -> str:
    if not ts:
        return "—"
    try:
        return time.strftime("%Y-%m-%d %H:%M:%S", time.localtime(float(ts)))
    except Exception:  # noqa: BLE001
        return "—"


def _row(name: str, status: str, detail: str = "", advice: str = "",
         last_ok: float = 0, last_error: str = "") -> dict:
    return {"name": name, "status": status, "detail": detail, "advice": advice,
            "last_ok": _fmt_time(last_ok), "last_error": str(last_error or "")[:160]}


def collect(ctx) -> list[dict]:
    """返回分模块诊断行；任何异常都转成“未知”而不是让设置窗口崩溃。"""
    rows: list[dict] = []

    # 1) 主窗口
    try:
        isl = ctx.island
        d = isl.diagnose() if hasattr(isl, "diagnose") else {"state": "unknown"}
        state = d.get("state", "unknown")
        ok = state not in ("fullscreen_hidden", "exiting")
        rows.append(_row("灵动岛主窗口", "正常" if ok else "暂时隐藏",
                         f"状态={state} · 页面={d.get('page', '—')} · 展开={d.get('expanded')} · "
                         f"穿透={d.get('passthrough')} · 定时器={'运行' if d.get('timer_active') else '停止'}",
                         "" if ok else "全屏应用退出或关闭程序后会恢复。"))
    except Exception as e:  # noqa: BLE001
        rows.append(_row("灵动岛主窗口", "诊断失败", str(e), "重启灵动 moss 后重试。"))

    # 2) Dock
    try:
        dock = ctx.dock
        d = dock.diagnose() if hasattr(dock, "diagnose") else {}
        if not d.get("enabled"):
            rows.append(_row("Dock 栏", "已关闭", "Dock 栏当前被禁用", "在设置 → Dock 栏中启用。"))
        else:
            rows.append(_row("Dock 栏", "正常" if d.get("visible") else "已隐藏",
                             f"状态={d.get('state', '—')} · 图标 {d.get('icons', 0)} 个 · 层级={d.get('z_mode')} · "
                             f"定时器={d.get('timers')}",
                             "" if d.get("visible") or d.get("hidden_by_auto") else "检查是否开启了自动隐藏。"))
    except Exception as e:  # noqa: BLE001
        rows.append(_row("Dock 栏", "诊断失败", str(e), "重启灵动 moss 后重试。"))

    # 3) 后台服务
    try:
        running = []
        for name in ("weather", "stocks", "notify", "focus", "schedule", "todo", "wireless", "media", "audio", "camera"):
            svc = getattr(ctx, name, None)
            if svc is None or QtCore is None or not hasattr(svc, "findChildren"):
                continue
            try:
                timers = [t for t in svc.findChildren(QtCore.QTimer) if t.isActive()]
            except Exception:  # noqa: BLE001
                timers = []
            if timers:
                running.append(f"{name}×{len(timers)}")
        rows.append(_row("后台服务", "正常", "运行中的服务定时器：" + ("、".join(running) if running else "无（均为按需或已关闭）"),
                         "关闭的功能不应再启动定时器；如仍有残留可在对应设置页关闭后重开。"))
    except Exception as e:  # noqa: BLE001
        rows.append(_row("后台服务", "诊断失败", str(e), ""))

    # 4) 实时字幕与模型
    try:
        lv = ctx.live
        st = lv.diagnostics() if hasattr(lv, "diagnostics") else {}
        ready = st.get("model_ready")
        status = "正常" if st.get("running") else ("模型就绪" if ready else "模型未就绪")
        detail = (f"运行={st.get('running')} · 下载={st.get('downloading')} · 音频={st.get('audio', '—')} · "
                  f"识别={st.get('asr', '—')} · 翻译={st.get('translate', '—')} · 状态={st.get('status', '—')}")
        advice = "" if ready else "打开 翻译与代理 → 实时字幕模型，点击检测并下载缺失模型（约 630MB）。"
        if st.get("error"):
            advice = str(st["error"])
        rows.append(_row("实时字幕", status, detail, advice, st.get("last_ok", 0), st.get("last_error", "")))
    except Exception as e:  # noqa: BLE001
        rows.append(_row("实时字幕", "诊断失败", str(e), ""))

    # 5) 网络相关服务（天气 / 行情 / 翻译 / 模型下载）
    labels = {"weather": "天气", "stocks": "行情", "translate": "翻译", "live.download": "字幕模型下载", "live.asr": "字幕识别"}
    snap = netstate.snapshot()
    if not snap:
        rows.append(_row("网络与翻译", "尚未请求", "还没有网络请求记录", "打开天气/翻译页刷新一次即可看到状态。"))
    for key, n in sorted(snap.items()):
        adv = _STATE_ADVICE.get(n.get("state"), "稍后重试。")
        rows.append(_row(labels.get(key, key), netstate.label(n.get("state", "")),
                         n.get("detail") or "", adv, n.get("last_ok", 0), n.get("error", "")))

    # 6) 通知与勿扰
    try:
        nt = ctx.notify
        dnd = nt.dnd_active() if hasattr(nt, "dnd_active") else bool(cfg.get("notify.dnd", False))
        rows.append(_row("通知渠道", "免打扰中" if dnd else "正常",
                         f"免打扰={'开' if dnd else '关'} · 历史 {len(nt.history)} 条 · "
                         f"静音应用 {len(cfg.get('notify.muted_apps') or [])} 个"
                         if hasattr(nt, "history") else "服务已加载",
                         "如需恢复弹窗，关闭通知免打扰或结束专注。"))
    except Exception as e:  # noqa: BLE001
        rows.append(_row("通知渠道", "诊断失败", str(e), ""))

    # 7) 无线设备扫描
    try:
        wl = getattr(ctx, "wireless", None)
        if wl is None:
            rows.append(_row("无线设备扫描", "未加载", "服务不存在", ""))
        else:
            active = bool(cfg.get("island.show_wireless", True))
            rows.append(_row("无线设备扫描", "正常" if active else "已关闭",
                             "收起态无线设备显示已开启（按需扫描）" if active else "收起态不显示无线设备，不会轮询。",
                             "" if active else "需要时在 外观 → 收起态组件 中开启。"))
    except Exception as e:  # noqa: BLE001
        rows.append(_row("无线设备扫描", "诊断失败", str(e), ""))

    # 8) 摄像头使用检测（不输出设备路径 / 应用完整路径等隐私信息）
    try:
        cam = getattr(ctx, "camera", None)
        if cam is None:
            rows.append(_row("摄像头检测", "未加载", "摄像头服务不存在", ""))
        else:
            d = cam.diagnostics() if hasattr(cam, "diagnostics") else {}
            st = d.get("state", "unknown")
            label = {"in_use": "正在使用", "unused": "正常", "unavailable": "检测不可用",
                     "unknown": "状态未知"}.get(st, "状态未知")
            if not d.get("running"):
                label = "未运行"
            detail = (f"状态={st} · 受支持={bool(d.get('supported'))} · 活动应用数={d.get('active_count', 0)} · "
                      f"方式={d.get('backend', '—')} · 更新={d.get('watch_mode') or '—'} · "
                      f"提醒={'开' if cfg.get('camera.enabled', True) else '关'} · "
                      f"最近检测={_fmt_time(d.get('last_check'))}")
            if d.get("reason"):
                detail += f" · 说明={d.get('reason')}"
            advice = ""
            if st == "unavailable":
                advice = "当前 Windows 环境未提供可读取的摄像头使用记录；不会将未知状态显示为未使用。"
            elif st == "unknown":
                advice = "读取摄像头使用记录失败，稍后会自动重试；若持续未知请检查系统权限。"
            elif st == "in_use":
                advice = "有应用正在使用摄像头；提醒与收起态标识由 设置 → 摄像头提醒 控制。"
            rows.append(_row("摄像头检测", label, detail, advice))
    except Exception as e:  # noqa: BLE001
        rows.append(_row("摄像头检测", "诊断失败", str(e), ""))

    # 9) 关键数据文件
    try:
        files = {"config.json": CONFIG_PATH}
        for name in ("todo.json", "schedule.json", "focus_daily.json"):
            files[name] = DATA_DIR / name
        parts = [f"{n}:{'存在' if p.exists() else '未创建'}" for n, p in files.items()]
        rows.append(_row("关键数据文件", "正常", "目录=" + str(DATA_DIR) + " · " + "，".join(parts),
                         "数据文件缺失会在首次使用时自动创建；不要手动删除 config.json。"))
    except Exception as e:  # noqa: BLE001
        rows.append(_row("关键数据文件", "诊断失败", str(e), ""))

    # 9) 线程
    try:
        names = sorted({t.name for t in threading.enumerate() if t is not threading.main_thread()})
        rows.append(_row("后台线程", "正常", f"活动线程 {len(names)} 个：" + ("、".join(names[:12]) if names else "无"),
                         "关闭字幕等功能后线程应逐步归零；长期残留请重启程序。"))
    except Exception as e:  # noqa: BLE001
        rows.append(_row("后台线程", "诊断失败", str(e), ""))
    return rows


def format_report(rows: list[dict]) -> str:
    """生成可复制的纯文本报告；只包含状态字段，不包含任何凭证。"""
    lines = [f"灵动 moss 功能诊断 · {time.strftime('%Y-%m-%d %H:%M:%S')}", ""]
    for r in rows:
        lines.append(f"[{r['status']}] {r['name']}")
        if r.get("detail"):
            lines.append(f"  当前: {r['detail']}")
        lines.append(f"  最近成功时间: {r['last_ok']}")
        if r.get("last_error"):
            lines.append(f"  最近错误: {r['last_error']}")
        if r.get("advice"):
            lines.append(f"  建议: {r['advice']}")
        lines.append("")
    return "\n".join(lines).strip()