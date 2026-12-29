"""在一个看不见的 Windows 桌面上运行程序：窗口是真的，但不会出现在用户的屏幕上，也抢不走焦点。

    python scripts/dev/hidden_desktop.py 程序 参数...    最多等 60 秒，打印退出码、用时和内存峰值

离屏的 Qt 没有真正的 Windows 窗口，查不了边框、窗口切换、另一个程序的窗口和显卡呈现，这时用它。
它启动的程序再启动别的程序，也都留在这个桌面上。别的测试用 Desktop，例如 tests/verify_release.py。
"""
from __future__ import annotations

import contextlib
import ctypes
import msvcrt
import os
import subprocess
import sys
import time
from ctypes import wintypes
from pathlib import Path

NAME = "ipatest"
user, kernel = ctypes.WinDLL("user32", use_last_error=True), ctypes.WinDLL("kernel32", use_last_error=True)
psapi = ctypes.WinDLL("psapi")
psapi.GetProcessMemoryInfo.argtypes = [wintypes.HANDLE, ctypes.c_void_p, wintypes.DWORD]
user.CreateDesktopW.restype = wintypes.HANDLE
user.CreateDesktopW.argtypes = [wintypes.LPCWSTR, wintypes.LPCWSTR, ctypes.c_void_p, wintypes.DWORD, wintypes.DWORD, ctypes.c_void_p]
user.CloseDesktop.argtypes = [wintypes.HANDLE]
WINDOW_VISITOR = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
user.EnumDesktopWindows.argtypes = [wintypes.HANDLE, WINDOW_VISITOR, wintypes.LPARAM]


class StartupInfo(ctypes.Structure):
    _fields_ = [("cb", wintypes.DWORD), ("reserved", wintypes.LPWSTR), ("desktop", wintypes.LPWSTR), ("title", wintypes.LPWSTR),
                ("place", wintypes.DWORD * 7), ("flags", wintypes.DWORD), ("show", wintypes.WORD), ("more", wintypes.WORD),
                ("extra", ctypes.c_void_p), ("input", wintypes.HANDLE), ("output", wintypes.HANDLE), ("error", wintypes.HANDLE)]


class ProcessInfo(ctypes.Structure):
    _fields_ = [("process", wintypes.HANDLE), ("thread", wintypes.HANDLE), ("pid", wintypes.DWORD), ("tid", wintypes.DWORD)]


class MemoryCounters(ctypes.Structure):
    _fields_ = [("cb", wintypes.DWORD), ("faults", wintypes.DWORD)] + [(name, ctypes.c_size_t) for name in (
        "peak_working", "working", "a", "b", "c", "d", "pagefile", "peak_pagefile")]


def failed() -> OSError:
    return ctypes.WinError(ctypes.get_last_error())


class Desktop:
    def __enter__(self) -> "Desktop":
        self.handle = user.CreateDesktopW(NAME, None, None, 0, 0x10000000, None)  # GENERIC_ALL
        if not self.handle:
            raise failed()
        return self

    def __exit__(self, *_) -> None:
        user.CloseDesktop(self.handle)

    def start(self, command, cwd=None, env: dict[str, str] | None = None, log: Path | None = None) -> "Child":
        """标准输出和错误都写进 log。没有给出的工作目录和环境变量，和本进程一样。"""
        with open(log or "NUL", "wb") as sink, open("NUL", "rb") as nothing:
            for stream in (sink, nothing):
                kernel.SetHandleInformation(wintypes.HANDLE(msvcrt.get_osfhandle(stream.fileno())), 1, 1)  # 可以继承
            out = msvcrt.get_osfhandle(sink.fileno())
            startup = StartupInfo(cb=ctypes.sizeof(StartupInfo), desktop=NAME, flags=0x100,  # STARTF_USESTDHANDLES
                                  input=msvcrt.get_osfhandle(nothing.fileno()), output=out, error=out)
            variables = sorted((env if env is not None else dict(os.environ)).items(), key=lambda pair: pair[0].upper())
            block = ctypes.create_unicode_buffer("".join(f"{name}={value}\0" for name, value in variables) + "\0")
            line, info = ctypes.create_unicode_buffer(subprocess.list2cmdline([str(part) for part in command])), ProcessInfo()
            flags = 0x400 | subprocess.CREATE_NO_WINDOW  # CREATE_UNICODE_ENVIRONMENT
            if not kernel.CreateProcessW(None, line, None, None, True, flags, block, str(cwd) if cwd else None, ctypes.byref(startup),
                                         ctypes.byref(info)):
                raise failed()
        kernel.CloseHandle(info.thread)
        return Child(info.process, info.pid)

    def windows(self) -> list[tuple[int, int, str, str, bool]]:
        """这个桌面上的顶层窗口：句柄、进程号、类名、标题、是否显示。"""
        found = []

        def visit(window, _):
            owner, kind, title = wintypes.DWORD(), ctypes.create_unicode_buffer(256), ctypes.create_unicode_buffer(256)
            user.GetWindowThreadProcessId(window, ctypes.byref(owner))
            user.GetClassNameW(window, kind, 256)
            user.InternalGetWindowText(window, title, 256)
            found.append((window, owner.value, kind.value, title.value, bool(user.IsWindowVisible(window))))
            return True
        user.EnumDesktopWindows(self.handle, WINDOW_VISITOR(visit), 0)
        return found


class Child:
    def __init__(self, handle: int, pid: int):
        self.handle, self.pid = wintypes.HANDLE(handle), pid

    def wait(self, seconds: float) -> int | None:
        """退出码；到时间还没有结束就是 None。"""
        if kernel.WaitForSingleObject(self.handle, int(seconds * 1000)):
            return None
        code = wintypes.DWORD()
        kernel.GetExitCodeProcess(self.handle, ctypes.byref(code))
        return code.value

    def kill(self) -> None:
        kernel.TerminateProcess(self.handle, 1)

    def peak_memory(self) -> int:
        counters = MemoryCounters(cb=ctypes.sizeof(MemoryCounters))
        psapi.GetProcessMemoryInfo(self.handle, ctypes.byref(counters), counters.cb)
        return counters.peak_pagefile


def main() -> int:
    with contextlib.suppress(AttributeError):
        sys.stdout.reconfigure(encoding="utf8")
    with Desktop() as desktop:
        begin = time.time()
        child = desktop.start(sys.argv[1:])
        code = child.wait(60)
        print("exit", 259 if code is None else code, f"{time.time() - begin:.1f} s", f"peak private {child.peak_memory() >> 20} MB")
        if code is None:
            child.kill()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
