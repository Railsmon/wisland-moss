# -*- coding: utf-8 -*-
"""GitHub 更新检测：检查 Railsmon/wsl-moss 最新版本。"""
from __future__ import annotations

import json
import re
import urllib.request

APP_VERSION = "1.3.0"
REPO_URL = "https://github.com/Railsmon/wsl-moss"
RELEASES_URL = f"{REPO_URL}/releases"
API_LATEST = "https://api.github.com/repos/Railsmon/wsl-moss/releases/latest"
API_TAGS = "https://api.github.com/repos/Railsmon/wsl-moss/tags?per_page=1"


def parse_version(v: str) -> tuple[int, ...]:
    nums = [int(x) for x in re.findall(r"\d+", str(v or ""))]
    return tuple(nums) if nums else (0,)


def is_newer(latest: str, current: str = APP_VERSION) -> bool:
    a, b = parse_version(latest), parse_version(current)
    n = max(len(a), len(b))
    return a + (0,) * (n - len(a)) > b + (0,) * (n - len(b))


def check_github_update(timeout: float = 6.0) -> dict:
    """查询 GitHub Releases / Tags，返回 {ok, has_update, current, latest, url, notes, error}。"""
    headers = {"User-Agent": f"wsl-moss/{APP_VERSION}", "Accept": "application/vnd.github+json"}
    try:
        req = urllib.request.Request(API_LATEST, headers=headers)
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            data = json.loads(resp.read().decode("utf-8", "replace"))
        tag = str(data.get("tag_name") or data.get("name") or "").strip()
        url = str(data.get("html_url") or RELEASES_URL)
        notes = str(data.get("name") or tag)
        return {
            "ok": True,
            "has_update": is_newer(tag, APP_VERSION),
            "current": APP_VERSION,
            "latest": tag or APP_VERSION,
            "url": url,
            "notes": notes,
        }
    except urllib.error.HTTPError as e:
        if e.code == 404:
            try:
                req = urllib.request.Request(API_TAGS, headers=headers)
                with urllib.request.urlopen(req, timeout=timeout) as resp:
                    tags = json.loads(resp.read().decode("utf-8", "replace"))
                if isinstance(tags, list) and tags:
                    tag = str(tags[0].get("name") or "").strip()
                    return {
                        "ok": True,
                        "has_update": is_newer(tag, APP_VERSION),
                        "current": APP_VERSION,
                        "latest": tag or APP_VERSION,
                        "url": RELEASES_URL,
                        "notes": tag,
                    }
                return {
                    "ok": True,
                    "has_update": False,
                    "current": APP_VERSION,
                    "latest": APP_VERSION,
                    "url": REPO_URL,
                    "notes": "仓库暂无 Release",
                }
            except Exception as ex:  # noqa: BLE001
                return {"ok": False, "has_update": False, "current": APP_VERSION, "error": str(ex), "url": RELEASES_URL}
        return {"ok": False, "has_update": False, "current": APP_VERSION, "error": f"HTTP {e.code}", "url": RELEASES_URL}
    except Exception as e:  # noqa: BLE001
        return {"ok": False, "has_update": False, "current": APP_VERSION, "error": str(e), "url": RELEASES_URL}
