# -*- coding: utf-8 -*-
"""GitHub 更新检测与下载：支持本地代理（Clash）与国内 GitHub 加速镜像。"""
from __future__ import annotations

import json
import os
import re
import urllib.request

APP_VERSION = "0.2.0"
REPO_URL = "https://github.com/Railsmon/wisland-moss"
RELEASES_URL = f"{REPO_URL}/releases"
API_LATEST = "https://api.github.com/repos/Railsmon/wisland-moss/releases/latest"
API_TAGS = "https://api.github.com/repos/Railsmon/wisland-moss/tags?per_page=1"

# 国内常用 GitHub 文件加速镜像（按优先级回退）
CN_MIRRORS = (
    "https://ghfast.top/",
    "https://gh-proxy.com/",
    "https://mirror.ghproxy.com/",
)


def parse_version(v: str) -> tuple[int, ...]:
    nums = [int(x) for x in re.findall(r"\d+", str(v or ""))]
    return tuple(nums) if nums else (0,)


def is_newer(latest: str, current: str = APP_VERSION) -> bool:
    a, b = parse_version(latest), parse_version(current)
    n = max(len(a), len(b))
    return a + (0,) * (n - len(a)) > b + (0,) * (n - len(b))


def _local_proxy_opener():
    try:
        from wisland.core.config import cfg
        port = int(cfg.get("clash.proxy_port") or 0)
        if port > 0:
            proxy = f"http://127.0.0.1:{port}"
            return urllib.request.build_opener(urllib.request.ProxyHandler({"http": proxy, "https": proxy}))
    except Exception:  # noqa: BLE001
        pass
    return None


def _urlopen(req: urllib.request.Request, timeout: float = 8.0):
    opener = _local_proxy_opener()
    if opener is not None:
        try:
            return opener.open(req, timeout=timeout)
        except Exception:  # noqa: BLE001
            pass
    try:
        return urllib.request.urlopen(req, timeout=timeout)
    except Exception:  # noqa: BLE001
        # 若系统代理未开启导致 WinError 10061，绕过系统代理直连
        direct = urllib.request.build_opener(urllib.request.ProxyHandler({}))
        return direct.open(req, timeout=timeout)


def _pick_asset(data: dict) -> tuple[str, str]:
    assets = data.get("assets") or []
    for ext in (".exe", ".zip"):
        for a in assets:
            name = str(a.get("name") or "")
            url = str(a.get("browser_download_url") or "")
            if name.lower().endswith(ext) and url:
                return name, url
    return "", ""


def _check_via_html(timeout: float = 6.0) -> dict | None:
    """当 api.github.com 限流(403)或不可达时，直接解析 releases/latest 跳转与页面附件（无限流限制）。"""
    headers = {"User-Agent": f"wisland-moss/{APP_VERSION}"}
    for url in (f"{RELEASES_URL}/latest", f"https://gh-proxy.com/{RELEASES_URL}/latest"):
        try:
            req = urllib.request.Request(url, headers=headers)
            with _urlopen(req, timeout=timeout) as resp:
                final_url = resp.geturl()
                html = resp.read(256_000).decode("utf-8", "replace")
            m_tag = re.search(r"/releases/tag/([^/?#\"'>\s]+)", final_url) or re.search(
                r"/releases/tag/([^/?#\"'>\s]+)", html
            )
            if not m_tag:
                continue
            tag = m_tag.group(1)
            asset_url = ""
            asset_name = ""
            for ext in (r"\.exe", r"\.zip"):
                ma = re.search(rf'href="([^"]*/releases/download/{re.escape(tag)}/([^"/?#]+{ext}))"', html, re.I)
                if ma:
                    href = ma.group(1)
                    asset_url = href if href.startswith("http") else f"https://github.com{href}"
                    asset_name = ma.group(2)
                    break
            return {
                "ok": True,
                "has_update": is_newer(tag, APP_VERSION),
                "current": APP_VERSION,
                "latest": tag,
                "url": f"{RELEASES_URL}/tag/{tag}",
                "asset_name": asset_name,
                "asset_url": asset_url,
                "notes": tag,
            }
        except Exception:  # noqa: BLE001
            continue
    return None


def check_github_update(timeout: float = 6.0) -> dict:
    """查询 GitHub Releases / Tags，返回 {ok, has_update, current, latest, url, asset_name, asset_url, notes, error}。"""
    headers = {"User-Agent": f"wisland-moss/{APP_VERSION}", "Accept": "application/vnd.github+json"}
    try:
        req = urllib.request.Request(API_LATEST, headers=headers)
        with _urlopen(req, timeout=timeout) as resp:
            data = json.loads(resp.read().decode("utf-8", "replace"))
        tag = str(data.get("tag_name") or data.get("name") or "").strip()
        url = str(data.get("html_url") or RELEASES_URL)
        notes = str(data.get("name") or tag)
        asset_name, asset_url = _pick_asset(data)
        return {
            "ok": True,
            "has_update": is_newer(tag, APP_VERSION),
            "current": APP_VERSION,
            "latest": tag or APP_VERSION,
            "url": url,
            "asset_name": asset_name,
            "asset_url": asset_url,
            "notes": notes,
        }
    except urllib.error.HTTPError as e:
        if e.code == 404:
            try:
                req = urllib.request.Request(API_TAGS, headers=headers)
                with _urlopen(req, timeout=timeout) as resp:
                    tags = json.loads(resp.read().decode("utf-8", "replace"))
                if isinstance(tags, list) and tags:
                    tag = str(tags[0].get("name") or "").strip()
                    return {
                        "ok": True,
                        "has_update": is_newer(tag, APP_VERSION),
                        "current": APP_VERSION,
                        "latest": tag or APP_VERSION,
                        "url": RELEASES_URL,
                        "asset_name": "",
                        "asset_url": "",
                        "notes": tag,
                    }
                return {
                    "ok": True,
                    "has_update": False,
                    "current": APP_VERSION,
                    "latest": APP_VERSION,
                    "url": REPO_URL,
                    "asset_name": "",
                    "asset_url": "",
                    "notes": "仓库暂无 Release",
                }
            except Exception as ex:  # noqa: BLE001
                return {"ok": False, "has_update": False, "current": APP_VERSION, "error": str(ex), "url": RELEASES_URL}
        html_res = _check_via_html(timeout)
        if html_res is not None:
            return html_res
        return {"ok": False, "has_update": False, "current": APP_VERSION, "error": f"HTTP {e.code}", "url": RELEASES_URL}
    except Exception as e:  # noqa: BLE001
        html_res = _check_via_html(timeout)
        if html_res is not None:
            return html_res
        return {"ok": False, "has_update": False, "current": APP_VERSION, "error": str(e), "url": RELEASES_URL}


def download_update(asset_url: str, dest_path: str, timeout: float = 30.0) -> str:
    """下载更新包：优先走本地代理，失败后自动回退国内 GitHub 加速镜像。"""
    if not asset_url:
        raise ValueError("缺少下载地址")
    candidates = [asset_url] + [m + asset_url for m in CN_MIRRORS]
    headers = {"User-Agent": f"wisland-moss/{APP_VERSION}"}
    last_err = None
    for u in candidates:
        try:
            req = urllib.request.Request(u, headers=headers)
            with _urlopen(req, timeout=timeout) as resp:
                os.makedirs(os.path.dirname(os.path.abspath(dest_path)), exist_ok=True)
                with open(dest_path, "wb") as f:
                    while True:
                        chunk = resp.read(65536)
                        if not chunk:
                            break
                        f.write(chunk)
            return dest_path
        except Exception as e:  # noqa: BLE001
            last_err = e
            continue
    raise RuntimeError(f"所有下载源均失败：{last_err}")
