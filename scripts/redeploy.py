# -*- coding: utf-8 -*-
"""停止灵动moss → 重建品牌启动器与快捷方式 → 重新启动。"""
import ctypes
import sys
import time
from pathlib import Path

import psutil

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))

import make_launcher  # noqa: E402


def stop() -> None:
    for p in psutil.process_iter(["pid", "exe"]):
        try:
            if "灵动moss" in (p.info.get("exe") or ""):
                print("stop", p.pid)
                p.terminate()
        except Exception:  # noqa: BLE001
            pass
    for _ in range(30):
        left = [p for p in psutil.process_iter(["exe"])
                if "灵动moss" in (p.info.get("exe") or "")]
        if not left:
            return
        time.sleep(0.3)


def main() -> int:
    stop()
    time.sleep(0.8)
    make_launcher.build()
    ctypes.windll.shell32.ShellExecuteW(None, "open", str(ROOT / "灵动moss.lnk"),
                                       None, str(ROOT), 1)
    time.sleep(8)
    alive = [(p.info["pid"], p.info["name"]) for p in psutil.process_iter(["pid", "name", "exe"])
             if "灵动moss" in (p.info.get("exe") or "")]
    print("running:", alive)
    return 0 if alive else 1


if __name__ == "__main__":
    sys.exit(main())
