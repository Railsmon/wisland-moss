# -*- coding: utf-8 -*-
"""GitHub 更新检测与下载：直连优先，失败后尝试 GitHub 加速镜像。

本模块不依赖 Clash 配置；保留 check_github_update() 和 download_update() 接口。
"""
from __future__ import annotations

import json
import os
import re
import threading
import urllib.error
import urllib.request
from typing import Any

APP_VERSION = "0.5.1"
REPO_URL = "https://github.com/Railsmon/wisland-moss"
RELEASES_URL = f"{REPO_URL}/releases"
API_LATEST = "https://api.github.com/repos/Railsmon/wisland-moss/releases/latest"
API_TAGS = "https://api.github.com/repos/Railsmon/wisland-moss/tags?per_page=1"

# 镜像只作为备用线路；镜像服务可用性会变化，失败后会继续尝试下一条线路。
CN_MIRRORS = (
    "https://ghfast.top/",
    "https://gh-proxy.com/",
    "https://mirror.ghproxy.com/",
)

USER_AGENT = f"wisland-moss/{APP_VERSION}"


def parse_version(version: str) -> tuple[int, ...]:
    """从 v0.2.0 等标签中提取数字版本。"""
    numbers = [int(item) for item in re.findall(r"\d+", str(version or ""))]
    return tuple(numbers) if numbers else (0,)


def is_newer(latest: str, current: str = APP_VERSION) -> bool:
    latest_parts = parse_version(latest)
    current_parts = parse_version(current)
    size = max(len(latest_parts), len(current_parts))
    latest_parts += (0,) * (size - len(latest_parts))
    current_parts += (0,) * (size - len(current_parts))
    return latest_parts > current_parts


def _url_candidates(url: str, use_mirrors: bool = True) -> list[str]:
    """生成原始地址及镜像地址，去重并保持优先级。"""
    candidates = [url]
    if use_mirrors and url.startswith("https://github.com/"):
        candidates.extend(mirror + url for mirror in CN_MIRRORS)
    elif use_mirrors and url.startswith("https://api.github.com/"):
        candidates.extend(mirror + url for mirror in CN_MIRRORS)
    return list(dict.fromkeys(candidates))


_DIRECT_OPENER = None
_DIRECT_LOCK = threading.Lock()


def _direct_opener():
    """绕过环境代理的 opener 只建一次（每次 build_opener 都要重读系统证书库）。"""
    global _DIRECT_OPENER
    if _DIRECT_OPENER is None:
        with _DIRECT_LOCK:
            if _DIRECT_OPENER is None:
                _DIRECT_OPENER = urllib.request.build_opener(urllib.request.ProxyHandler({}))
    return _DIRECT_OPENER


def _open_one(url: str, timeout: float):
    """对单个地址先使用系统默认网络设置，再尝试不使用环境代理的直连。"""
    request = urllib.request.Request(
        url,
        headers={
            "User-Agent": USER_AGENT,
            "Accept": "application/vnd.github+json, application/atom+xml, text/html, */*",
        },
    )
    errors: list[Exception] = []

    # 先遵循系统网络设置。
    try:
        return urllib.request.urlopen(request, timeout=timeout)
    except Exception as exc:  # noqa: BLE001
        errors.append(exc)

    # 再显式绕过环境代理，避免失效代理配置阻断直连。
    try:
        return _direct_opener().open(request, timeout=timeout)
    except Exception as exc:  # noqa: BLE001
        errors.append(exc)

    # 保留最后一个异常，便于上层展示实际错误。
    raise errors[-1]


def _read_url(url: str, timeout: float = 8.0, limit: int | None = None) -> tuple[bytes, str]:
    """按原始地址、镜像地址顺序请求，返回响应内容和最终 URL。"""
    errors: list[str] = []
    last_http_error: urllib.error.HTTPError | None = None
    for candidate in _url_candidates(url):
        try:
            with _open_one(candidate, timeout=timeout) as response:
                body = response.read() if limit is None else response.read(limit)
                return body, response.geturl()
        except urllib.error.HTTPError as exc:
            last_http_error = exc
            errors.append(f"{candidate}: HTTP {exc.code}")
        except Exception as exc:  # noqa: BLE001
            errors.append(f"{candidate}: {exc}")
    # 保留 HTTP 状态码（尤其是 404），让调用方能够区分“没有 Release”和网络故障。
    if last_http_error is not None:
        raise last_http_error
    detail = " | ".join(errors[-4:])
    raise RuntimeError(f"请求所有线路均失败：{detail or '未知网络错误'}")


def _pick_asset(data: dict[str, Any]) -> tuple[str, str]:
    assets = data.get("assets") or []
    # 优先提供 Windows 安装包，其次提供 zip 压缩包。
    for extension in (".exe", ".zip"):
        for asset in assets:
            name = str(asset.get("name") or "")
            url = str(asset.get("browser_download_url") or "")
            if name.lower().endswith(extension) and url:
                return name, url
    return "", ""


def _make_result(
    tag: str,
    url: str,
    notes: str = "",
    asset_name: str = "",
    asset_url: str = "",
) -> dict[str, Any]:
    return {
        "ok": True,
        "has_update": is_newer(tag, APP_VERSION),
        "current": APP_VERSION,
        "latest": tag or APP_VERSION,
        "url": url or RELEASES_URL,
        "asset_name": asset_name,
        "asset_url": asset_url,
        "notes": notes or tag,
    }


def _check_via_api(timeout: float = 8.0) -> dict[str, Any]:
    try:
        raw, _ = _read_url(API_LATEST, timeout=timeout)
        data = json.loads(raw.decode("utf-8", "replace"))
        tag = str(data.get("tag_name") or data.get("name") or "").strip()
        if not tag:
            raise ValueError("GitHub API 返回的数据中没有版本标签 tag_name")
        asset_name, asset_url = _pick_asset(data)
        return _make_result(
            tag=tag,
            url=str(data.get("html_url") or RELEASES_URL),
            notes=str(data.get("body") or data.get("name") or tag),
            asset_name=asset_name,
            asset_url=asset_url,
        )
    except urllib.error.HTTPError as exc:
        if exc.code != 404:
            raise
        # 没有正式 Release 时，尝试读取最新 Git tag。
        raw, _ = _read_url(API_TAGS, timeout=timeout)
        tags = json.loads(raw.decode("utf-8", "replace"))
        if isinstance(tags, list) and tags:
            tag = str(tags[0].get("name") or "").strip()
            if tag:
                return _make_result(tag, f"{REPO_URL}/tree/{tag}", notes=tag)
        return {
            "ok": True,
            "has_update": False,
            "current": APP_VERSION,
            "latest": APP_VERSION,
            "url": REPO_URL,
            "asset_name": "",
            "asset_url": "",
            "notes": "仓库暂无 Release 或 Tag",
        }


def _check_via_atom(timeout: float = 8.0) -> dict[str, Any] | None:
    """通过 Releases Atom 订阅源获取最新版本。"""
    url = f"{RELEASES_URL}.atom"
    try:
        raw, _ = _read_url(url, timeout=timeout, limit=256_000)
        xml = raw.decode("utf-8", "replace")
        match = re.search(r"/releases/tag/([^<\"'/?#]+)", xml)
        if not match:
            return None
        tag = match.group(1).strip()
        return _make_result(tag, f"{RELEASES_URL}/tag/{tag}", notes=tag)
    except Exception:  # noqa: BLE001
        return None


def _check_via_html(timeout: float = 8.0) -> dict[str, Any] | None:
    """解析 Releases/latest 页面，作为 API 和 Atom 失败时的备用方式。"""
    url = f"{RELEASES_URL}/latest"
    try:
        raw, final_url = _read_url(url, timeout=timeout, limit=512_000)
        html = raw.decode("utf-8", "replace")
        match = re.search(r"/releases/tag/([^/?#\"'>\s]+)", final_url)
        if not match:
            match = re.search(r"/releases/tag/([^/?#\"'>\s]+)", html)
        if not match:
            return None

        tag = match.group(1)
        asset_name = ""
        asset_url = ""
        for extension in (r"\.exe", r"\.zip"):
            asset_match = re.search(
                rf'href="([^\"]*/releases/download/{re.escape(tag)}/([^\"/?#]+{extension}))"',
                html,
                re.IGNORECASE,
            )
            if asset_match:
                href = asset_match.group(1)
                asset_url = href if href.startswith("http") else f"https://github.com{href}"
                asset_name = asset_match.group(2)
                break
        return _make_result(
            tag,
            f"{RELEASES_URL}/tag/{tag}",
            notes=tag,
            asset_name=asset_name,
            asset_url=asset_url,
        )
    except Exception:  # noqa: BLE001
        return None


def check_github_update(timeout: float = 8.0) -> dict[str, Any]:
    """检查最新版本，返回兼容原项目的结果字典。"""
    errors: list[str] = []

    try:
        return _check_via_api(timeout=timeout)
    except Exception as exc:  # noqa: BLE001
        errors.append(f"GitHub API：{exc}")

    # 备用顺序：Atom -> Releases 页面。
    for checker, label in ((_check_via_atom, "Atom"), (_check_via_html, "Releases 页面")):
        result = checker(timeout=timeout)
        if result is not None:
            return result
        errors.append(f"{label}：请求或解析失败")

    return {
        "ok": False,
        "has_update": False,
        "current": APP_VERSION,
        "latest": "",
        "url": RELEASES_URL,
        "asset_name": "",
        "asset_url": "",
        "notes": "",
        "error": "更新检测失败。\n" + "\n".join(errors),
    }


def download_update(asset_url: str, dest_path: str, timeout: float = 30.0) -> str:
    """下载更新包：原始 GitHub 地址优先，失败后尝试备用镜像。"""
    if not asset_url:
        raise ValueError("缺少下载地址")

    errors: list[str] = []
    for candidate in _url_candidates(asset_url):
        temp_path = dest_path + ".download"
        try:
            os.makedirs(os.path.dirname(os.path.abspath(dest_path)), exist_ok=True)
            with _open_one(candidate, timeout=timeout) as response, open(temp_path, "wb") as output:
                while True:
                    chunk = response.read(64 * 1024)
                    if not chunk:
                        break
                    output.write(chunk)
            # 下载成功后再替换目标文件，避免失败时留下半个安装包。
            os.replace(temp_path, dest_path)
            return dest_path
        except Exception as exc:  # noqa: BLE001
            errors.append(f"{candidate}: {exc}")
            try:
                if os.path.exists(temp_path):
                    os.remove(temp_path)
            except OSError:
                pass

    raise RuntimeError("所有下载线路均失败：" + " | ".join(errors[-4:]))


