# -*- coding: utf-8 -*-
"""用品牌启动器重启灵动moss（避免 self -c 时误杀自身）。"""
import subprocess
import sys
import time
from pathlib import Path

import psutil

ROOT = Path(__file__).resolve().parents[1]
EXE = ROOT / "runtime" / "灵动moss.exe"
RUN = ROOT / "run.pyw"


def main() -> int:
    old = []
    for p in psutil.process_iter(["pid", "name", "cmdline"]):
        try:
            name = (p.info.get("name") or "").lower()
            cl = " ".join(p.info.get("cmdline") or [])
            if name == "pythonw.exe" and "run.pyw" in cl:
                old.append(p)
        except Exception:  # noqa: BLE001
            pass
    for p in old:
        print("stop", p.pid)
        p.terminate()
    for p in old:
        try:
            p.wait(6)
        except Exception:  # noqa: BLE001
            p.kill()
    time.sleep(1.2)

    subprocess.Popen([str(EXE), "-B", str(RUN)], cwd=str(ROOT),
                     creationflags=0x00000008 | 0x00000200, close_fds=True)
    time.sleep(7)
    new = []
    for p in psutil.process_iter(["pid", "name", "exe"]):
        try:
            if "灵动moss" in (p.info.get("exe") or ""):
                new.append((p.info["pid"], p.info["name"]))
        except Exception:  # noqa: BLE001
            pass
    print("started:", new)
    return 0 if new else 1


if __name__ == "__main__":
    sys.exit(main())
