# -*- coding: utf-8 -*-
"""双击运行（无控制台）：用 .venv\\Scripts\\pythonw.exe run.pyw"""
import os

# 限制 OpenBLAS / OpenMP 的线程缓冲：20 核机器上默认每个线程会预留 32MB 提交内存（numpy 一导入就多占 ~620MB）。
# 灵动moss 的数值计算都发生在很小的缩略图/音频数组上，单线程足够且更省内存。
for _k in ("OPENBLAS_NUM_THREADS", "OMP_NUM_THREADS", "MKL_NUM_THREADS", "NUMEXPR_NUM_THREADS"):
    os.environ.setdefault(_k, "1")

import sys
import threading
import traceback

ROOT = os.path.dirname(os.path.abspath(__file__))


def _relaunch_windowless():
    """uv 创建的 .venv 里 Scripts\\pythonw.exe 其实是控制台程序，直接用它启动（例如旧的开机自启项、
    电脑管家恢复的启动项）会弹出终端窗口，关掉窗口灵动岛也会退出。
    检测到自己挂在控制台上时，改用基础解释器的 pythonw.exe 重新启动自己并立即退出。"""
    if os.environ.get("WISLAND_CONSOLE") or os.environ.get("WISLAND_RELAUNCHED"):
        return
    try:
        import ctypes
        if not ctypes.windll.kernel32.GetConsoleWindow():
            return
        import subprocess
        base = os.path.dirname(getattr(sys, "_base_executable", "") or sys.executable)
        pyw = os.path.join(base, "pythonw.exe")
        if not os.path.isfile(pyw):
            return
        env = dict(os.environ, WISLAND_RELAUNCHED="1")
        venv_py = os.path.join(sys.prefix, "Scripts", "python.exe")
        if sys.prefix != sys.base_prefix and os.path.isfile(venv_py):
            env["__PYVENV_LAUNCHER__"] = venv_py
        subprocess.Popen([pyw, os.path.abspath(__file__)] + sys.argv[1:], cwd=ROOT, env=env,
                         creationflags=0x00000008 | 0x00000200,   # DETACHED_PROCESS | NEW_PROCESS_GROUP
                         close_fds=True)
    except Exception:
        return
    os._exit(0)


_relaunch_windowless()
sys.path.insert(0, ROOT)
os.chdir(ROOT)

class _Tee:
    """日志始终写入 data/wisland.log；有控制台时同时输出到控制台。

    所有输出先按「整行缓冲」再脱敏，避免 API Key / 密码 / 验证码等凭据写进日志；
    调试所需的时间、模块名、异常类型和普通路径仍会保留。
    """
    def __init__(self, *streams):
        self.streams = [x for x in streams if x is not None]
        self._buf = ""
        self._lock = threading.Lock()

    def _emit(self, text):
        if not text:
            return
        for x in self.streams:
            try:
                x.write(text)
            except Exception:
                pass

    _MAX_BUF = 64 * 1024        # 一直不出现换行时（例如进度输出）强制切块，缓冲不能无限长

    def write(self, s):
        from wisland.core.redact import hold_back, redact
        with self._lock:
            self._buf += str(s)
            # 按整块交给 redact：如果按行切，跨行（或被换行拆开）的密码就拼不回来，脱敏会漏
            idx = self._buf.rfind("\n")
            if idx >= 0:
                head, self._buf = self._buf[: idx + 1], self._buf[idx + 1:]
            elif len(self._buf) >= self._MAX_BUF:
                head, self._buf = self._buf, ""      # 无换行的超长输出：先整段脱敏写出去
            else:
                return
            tail = hold_back(head)          # 末尾可能只是凭据的前半截：扣住，等下一块拼齐
            if tail:
                self._buf = tail + self._buf
                head = head[: len(head) - len(tail)]
                if not head:
                    return
            self._emit(redact(head))

    def flush(self):
        from wisland.core.redact import redact
        with self._lock:
            if self._buf:
                self._emit(redact(self._buf))
                self._buf = ""
        for x in self.streams:
            try:
                x.flush()
            except Exception:
                pass


os.makedirs(os.path.join(ROOT, "data"), exist_ok=True)
_log = open(os.path.join(ROOT, "data", "wisland.log"), "a", encoding="utf-8", buffering=64 * 1024)
sys.stdout = _Tee(sys.stdout, _log)
sys.stderr = _Tee(sys.stderr, _log)

try:
    from wisland.app import main
    sys.exit(main())
except SystemExit:
    raise
except ImportError as e:
    traceback.print_exc()
    import ctypes
    recovery = ("请重新运行 灵动moss 安装程序以修复运行环境。" if os.path.isfile(os.path.join(ROOT, "runtime", "pythonw.exe"))
                else "请双击项目文件夹里的 setup.bat 安装依赖，再双击 wisland.vbs 启动。")
    ctypes.windll.user32.MessageBoxW(None, f"缺少依赖：{e}\n\n当前 Python：{sys.executable}\n\n{recovery}",
                                    "灵动moss 启动失败", 0x10)
    sys.exit(1)
except Exception:
    traceback.print_exc()
    raise
