# -*- coding: utf-8 -*-
"""Dock 布局导入/导出：格式校验、版本兼容、路径隐私与失败不破坏现有配置。"""
from __future__ import annotations

import copy
import json
import os

from .config import cfg, expand

SCHEMA = "wisland-dock-layout"
VERSION = 1

DOCK_FIELDS = [
    "edge", "offset", "edge_margin", "bg_style", "bg_opacity", "corner_radius", "show_border",
    "icon_size", "icon_gap", "zoom_scale", "show_reflection", "hover_label", "show_running_dot",
    "items", "auto_hide", "z_mode", "show_apps",
]

_ENUMS = {
    "edge": {"bottom", "left", "right"},
    "bg_style": {"glass", "solid", "pill", "shelf", "none"},
    "z_mode": {"normal", "bottom", "top"},
}
_RANGES = {
    "offset": (0.0, 1.0),
    "bg_opacity": (0.0, 100.0),
    "zoom_scale": (1.0, 2.4),
    "icon_size": (28, 72),
    "icon_gap": (4, 28),
    "corner_radius": (0, 28),
    "edge_margin": (0, 48),
}


def export_layout(include_paths: bool = False) -> dict:
    """导出当前布局。默认不写入本地应用的绝对路径，只保留名称 / 类型 / 顺序。"""
    dock = cfg.get("dock") or {}
    data = {k: copy.deepcopy(dock.get(k)) for k in DOCK_FIELDS if k in dock}
    launchers = []
    for it in (cfg.get("launcher") or []):
        if not isinstance(it, dict):
            continue
        row = {"name": it.get("name") or os.path.basename(str(it.get("path") or "")),
               "kind": it.get("kind") or ("folder" if os.path.isdir(expand(str(it.get("path") or ""))) else "app")}
        if include_paths:
            row["path"] = it.get("path") or ""
            if it.get("icon"):
                row["icon"] = it.get("icon")
            if it.get("args"):
                row["args"] = it.get("args")
        launchers.append(row)
    data["launcher_order"] = launchers
    return {"schema": SCHEMA, "version": VERSION, "include_paths": bool(include_paths), "dock": data}


def validate_layout(obj) -> tuple[bool, str, dict]:
    if not isinstance(obj, dict):
        return False, "文件格式不对：不是 JSON 对象", {}
    if obj.get("schema") != SCHEMA:
        return False, "不是灵动 moss 的 Dock 布局文件（schema 不匹配）", {}
    ver = obj.get("version")
    if not isinstance(ver, int) or ver < 1 or ver > VERSION:
        return False, f"布局版本不兼容：文件版本 {ver}，当前支持 {VERSION}", {}
    dock = obj.get("dock")
    if not isinstance(dock, dict):
        return False, "布局文件缺少 dock 配置", {}
    clean = {}
    for k in DOCK_FIELDS:
        if k not in dock:
            continue
        v = dock[k]
        if k in _ENUMS:
            if v not in _ENUMS[k]:
                return False, f"字段 {k} 的取值无效：{v!r}", {}
        elif k in _RANGES:
            if isinstance(v, bool) or not isinstance(v, (int, float)):
                return False, f"字段 {k} 应该是数字", {}
            lo, hi = _RANGES[k]
            if not (lo <= float(v) <= hi):
                return False, f"字段 {k} 超出范围 [{lo}, {hi}]：{v}", {}
        elif k in ("show_border", "show_reflection", "hover_label", "show_running_dot",
                   "auto_hide", "show_apps"):
            if not isinstance(v, bool):
                return False, f"字段 {k} 应该是开关值", {}
        elif k == "items":
            if not isinstance(v, dict):
                return False, "dock.items 格式不对", {}
        clean[k] = copy.deepcopy(v)
    order = obj.get("launcher_order")
    if order is not None and not isinstance(order, list):
        return False, "launcher_order 应该是列表", {}
    clean["launcher_order"] = order or []
    clean["_include_paths"] = bool(obj.get("include_paths"))
    return True, "", clean


def apply_layout(clean: dict) -> tuple[bool, str]:
    """应用已校验的布局。失败前不写入任何配置；成功时先备份旧布局。"""
    from ..ui.pages.launch import make_launch_entry

    backup = {k: copy.deepcopy((cfg.get("dock") or {}).get(k)) for k in DOCK_FIELDS}
    backup_launcher = copy.deepcopy(cfg.get("launcher") or [])
    order = clean.get("launcher_order") or []
    cur_launcher = [dict(x) for x in (cfg.get("launcher") or []) if isinstance(x, dict)]
    skipped = 0
    added = 0
    if order:
        used = [False] * len(cur_launcher)
        new_list = []
        for row in order:
            if not isinstance(row, dict):
                continue
            name = str(row.get("name") or "")
            path = str(row.get("path") or "") if clean.get("_include_paths") else ""
            match = -1
            if path:
                pnorm = os.path.normcase(os.path.normpath(expand(path)))
                for i, it in enumerate(cur_launcher):
                    if not used[i] and os.path.normcase(os.path.normpath(expand(str(it.get("path") or "")))) == pnorm:
                        match = i
                        break
                if match < 0:
                    if os.path.exists(expand(path)):
                        entry = make_launch_entry(expand(path))
                        if name:
                            entry["name"] = name
                        new_list.append(entry)
                        added += 1
                    else:
                        skipped += 1
                    continue
            else:
                for i, it in enumerate(cur_launcher):
                    if not used[i] and (it.get("name") or os.path.basename(str(it.get("path") or ""))) == name:
                        match = i
                        break
                if match < 0:
                    # 没有路径的分享布局只重排当前已有同名应用，不凭空创建无效项目
                    skipped += 1
                    continue
            used[match] = True
            new_list.append(cur_launcher[match])
        # 未出现在布局里的现有项保留在末尾，避免“导入一次丢应用”
        for i, it in enumerate(cur_launcher):
            if not used[i]:
                new_list.append(it)
        cur_launcher = new_list

    dock_patch = {k: clean[k] for k in DOCK_FIELDS if k in clean}
    # 全部校验通过，开始写入
    cfg.set("dock.layout_backup", {"dock": backup, "launcher": backup_launcher}, save=False)
    for k, v in dock_patch.items():
        cfg.set("dock." + k, v, save=False)
    if order:
        cfg.set("launcher", cur_launcher, save=False)
    cfg.save()
    msg = f"已导入布局（新增 {added} 项，跳过 {skipped} 项本地不存在的应用）" if (added or skipped) else "已导入布局"
    return True, msg


def import_layout(text_or_obj) -> tuple[bool, str]:
    try:
        if isinstance(text_or_obj, str):
            # 既支持直接传文件路径，也支持直接传 JSON 文本（便于测试和分享剪贴板）
            p = text_or_obj
            if not p.lstrip().startswith("{") and os.path.isfile(p):
                with open(p, "r", encoding="utf-8") as f:
                    p = f.read()
            obj = json.loads(p)
        else:
            obj = text_or_obj
    except Exception as e:  # noqa: BLE001
        return False, f"布局文件不是有效 JSON：{e}"
    ok, msg, clean = validate_layout(obj)
    if not ok:
        return False, msg
    try:
        return apply_layout(clean)
    except Exception as e:  # noqa: BLE001
        return False, f"导入失败：{e}"


def restore_backup() -> tuple[bool, str]:
    bak = cfg.get("dock.layout_backup")
    if not isinstance(bak, dict) or not isinstance(bak.get("dock"), dict):
        return False, "还没有可恢复的布局备份"
    for k, v in (bak.get("dock") or {}).items():
        if k in DOCK_FIELDS and v is not None:
            cfg.set("dock." + k, copy.deepcopy(v), save=False)
    if isinstance(bak.get("launcher"), list):
        cfg.set("launcher", copy.deepcopy(bak["launcher"]), save=False)
    cfg.save()
    return True, "已恢复导入前的布局"