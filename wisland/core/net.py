# -*- coding: utf-8 -*-
"""轻量级 HTTP 客户端（基于标准库 urllib），避免启动时常驻导入 httpx/anyio 占用额外内存。"""
from __future__ import annotations

import json
import socket
import threading
import urllib.error
import urllib.parse
import urllib.request

# opener（含 HTTPS 处理器与 SSL 上下文）只建一次：每次 build_opener() 都会重新
# create_default_context() + load_default_certs()，读一遍系统证书库，几十毫秒就没了。
_OPENERS: dict[bool, urllib.request.OpenerDirector] = {}
_OPENERS_LOCK = threading.Lock()


def _opener(trust_env: bool) -> urllib.request.OpenerDirector:
    op = _OPENERS.get(trust_env)
    if op is None:
        with _OPENERS_LOCK:
            op = _OPENERS.get(trust_env)
            if op is None:
                op = (urllib.request.build_opener() if trust_env
                      else urllib.request.build_opener(urllib.request.ProxyHandler({})))
                _OPENERS[trust_env] = op
    return op


class TransportError(Exception):
    """网络连接或传输错误。"""


class TimeoutException(TransportError):
    """请求超时。"""


class HTTPStatusError(Exception):
    """HTTP 4xx/5xx 响应错误。"""

    def __init__(self, status_code: int, message: str = "", content: bytes = b""):
        super().__init__(message or f"HTTP {status_code}")
        self.status_code = status_code
        self.content = content


class Response:
    def __init__(self, status_code: int, content: bytes):
        self.status_code = status_code
        self.content = content

    @property
    def text(self) -> str:
        return self.content.decode("utf-8", "replace")

    def json(self):
        return json.loads(self.content.decode("utf-8"))

    def raise_for_status(self):
        if self.status_code >= 400:
            raise HTTPStatusError(self.status_code, f"HTTP {self.status_code}", self.content)


def request(
    method: str,
    url: str,
    *,
    params: dict | None = None,
    headers: dict | None = None,
    content: bytes | None = None,
    timeout: float = 10.0,
    trust_env: bool = True,
) -> Response:
    if params:
        sep = "&" if "?" in url else "?"
        url = url + sep + urllib.parse.urlencode(params)
    req = urllib.request.Request(url, data=content, headers=headers or {}, method=method.upper())
    opener = _opener(trust_env)
    try:
        with opener.open(req, timeout=timeout) as resp:
            return Response(resp.status, resp.read())
    except urllib.error.HTTPError as e:
        body = b""
        try:
            body = e.read()
        except Exception:  # noqa: BLE001
            pass
        return Response(int(e.code), body)
    except (TimeoutError, socket.timeout) as e:
        raise TimeoutException(str(e)) from e
    except urllib.error.URLError as e:
        if isinstance(e.reason, (TimeoutError, socket.timeout)):
            raise TimeoutException(str(e.reason)) from e
        raise TransportError(str(e.reason or e)) from e
    except OSError as e:
        raise TransportError(str(e)) from e


def get(
    url: str,
    *,
    params: dict | None = None,
    headers: dict | None = None,
    timeout: float = 10.0,
    trust_env: bool = True,
) -> Response:
    return request("GET", url, params=params, headers=headers, timeout=timeout, trust_env=trust_env)
