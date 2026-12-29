"""Runs a command with the D3D12 debug layer and prints the layer's messages.

The runner enables the layer when IPA_D3D12_DEBUG is set (d3d12_surface.cpp).
The layer reports through OutputDebugString, which no console shows; this
script reads those messages through the system debug buffer (DBWIN_BUFFER)
while the command runs. Only one reader can hold that buffer: close
DebugView or a debugger first.

    python scripts/dev/d3d12_messages.py [--all] -- .build/native/Release/ipa-runner-staged.exe APP ...

Without --all only lines from D3D12 that are errors or corruption reports are
printed, plus the line that names the removed device's reason.
"""
from __future__ import annotations

import argparse
import ctypes
import ctypes.wintypes as w
import os
import subprocess
import sys
import threading

BUFFER = 4096


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--all", action="store_true", help="print every debug message, also warnings and other processes'")
    parser.add_argument("--warp", action="store_true", help="also set IPA_D3D12_WARP=1")
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    command = args.command[1:] if args.command[:1] == ["--"] else args.command
    if not command:
        parser.error("no command")

    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.CreateEventW.restype = w.HANDLE
    kernel.CreateFileMappingW.restype = w.HANDLE
    kernel.MapViewOfFile.restype = ctypes.c_void_p
    kernel.MapViewOfFile.argtypes = [w.HANDLE, w.DWORD, w.DWORD, w.DWORD, ctypes.c_size_t]
    ready = kernel.CreateEventW(None, False, False, "DBWIN_BUFFER_READY")
    data = kernel.CreateEventW(None, False, False, "DBWIN_DATA_READY")
    mapping = kernel.CreateFileMappingW(w.HANDLE(-1), None, 4, 0, BUFFER, "DBWIN_BUFFER")  # PAGE_READWRITE
    if not ready or not data or not mapping:
        print("cannot open the system debug buffer", file=sys.stderr)
        return 2
    view = kernel.MapViewOfFile(mapping, 4, 0, 0, BUFFER)  # FILE_MAP_READ
    child: list[int] = []
    messages: list[str] = []
    done = threading.Event()

    def listen() -> None:
        kernel.SetEvent(ready)
        while not done.is_set():
            if kernel.WaitForSingleObject(data, 200) == 0:
                pid = ctypes.c_uint32.from_address(view).value
                text = ctypes.string_at(view + 4).decode("utf-8", "replace").rstrip()
                if args.all or (child and pid == child[0]):
                    messages.append(text)
                kernel.SetEvent(ready)

    reader = threading.Thread(target=listen, daemon=True)
    reader.start()
    env = dict(os.environ, IPA_D3D12_DEBUG="1")
    if args.warp:
        env["IPA_D3D12_WARP"] = "1"
    process = subprocess.Popen(command, env=env)
    child.append(process.pid)
    code = process.wait()
    done.set()
    reader.join(1)
    for text in messages:
        if args.all or ("D3D12" in text and ("ERROR" in text or "CORRUPTION" in text)):
            print(text)
    print(f"exit code {code}", file=sys.stderr)
    return code


if __name__ == "__main__":
    sys.exit(main())
