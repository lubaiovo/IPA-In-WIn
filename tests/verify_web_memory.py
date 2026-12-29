"""What the runner holds for web processes that have ended.
samples/native/web_view_memory.m opens eight web views, one after another. Each has a web process of its own, with
40 MB of its page's data, and all of its memory has to go with it: kern_exit.c proc_exit, vm_map.c vm_map_terminate."""
import argparse
import ctypes
import json
import re
import subprocess
import sys
import tempfile
import time
from ctypes import wintypes
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / "scripts")]
from build_native_dyld_sample import build_system_sample

APP = "dev.ipaworkbench.native.webviewmemory"
PAGES = 8


def build(output=None):
    return build_system_sample("WebViewMemory", "web_view_memory.m", "-framework", "UIKit", "-framework", "WebKit",
                               "-framework", "Foundation", "-fobjc-arc", **({"output_dir": Path(output)} if output else {}))


class Region(ctypes.Structure):
    _fields_ = [("base", ctypes.c_uint64), ("allocation", ctypes.c_uint64), ("allocated", wintypes.DWORD),
                ("partition", wintypes.WORD), ("size", ctypes.c_uint64), ("state", wintypes.DWORD),
                ("protection", wintypes.DWORD), ("type", wintypes.DWORD), ("end", wintypes.DWORD)]


def held(pid):
    """Private memory of a process in MB, and the address spaces it has set aside for guest processes."""
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.OpenProcess.restype = wintypes.HANDLE
    kernel.CloseHandle.argtypes = [wintypes.HANDLE]
    kernel.VirtualQueryEx.argtypes = [wintypes.HANDLE, ctypes.c_uint64, ctypes.POINTER(Region), ctypes.c_size_t]
    kernel.VirtualQueryEx.restype = ctypes.c_size_t
    process = kernel.OpenProcess(0x410, False, pid)  # query and read
    assert process, f"OpenProcess {ctypes.get_last_error()}"
    private, spaces, address, region = 0, {}, 0, Region()
    while kernel.VirtualQueryEx(process, address, ctypes.byref(region), ctypes.sizeof(region)):
        if region.state == 0x1000 and region.type == 0x20000:
            private += region.size
        if region.state != 0x10000:
            spaces[region.allocation] = spaces.get(region.allocation, 0) + region.size
        address = region.base + region.size
    kernel.CloseHandle(process)
    return private / 1e6, sum(size > 400e9 for size in spaces.values())


def verify(runner, scene_host, app, cache, shim, log, host_cache=None, timeout=240):
    log = Path(log)
    seen = []
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as work:
        work = Path(work)
        (work / "display.json").write_text(json.dumps({"profile": "iphone13", "orientation": "portrait"}))
        with log.open("wb") as stream:
            process = subprocess.Popen(
                [str(a) for a in (runner, scene_host, "--client-app", app, "--dyld-cache", cache, "--dyld-start",
                                  "--launchd-service", "com.apple.frontboard.systemappservices", "--shim", shim,
                                  "--hidden-window", "--mute-audio", "--device-state", work / "state",
                                  "--host-cache", host_cache or work / "cache",
                                  "--display-settings", work / "display.json", "--exec-timeout-ms", timeout * 1000,
                                  "--", APP)],
                stdout=stream, stderr=subprocess.STDOUT, creationflags=0x08000000)
        try:
            deadline = time.monotonic() + timeout
            for page in range(1, PAGES + 1):
                while f"WEB page {page} process".encode() not in log.read_bytes():
                    if process.poll() is not None or time.monotonic() > deadline:
                        raise AssertionError(f"the App did not reach page {page}, exit {process.poll()}")
                    time.sleep(.05)
                time.sleep(2)
                seen.append(held(process.pid))
            process.wait(60)
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()
    text = log.read_text("utf-8", "replace")
    report = ", ".join(f"{private:.0f} MB in {spaces}" for private, spaces in seen)
    assert len(re.findall(r"WEB page \d+ process \d+ gone", text)) == PAGES, "a web process did not end"
    assert "keeps its memory" not in text, "a process kept its memory"
    assert not process.returncode, f"exit {process.returncode}"
    # WebKit keeps one process ready for the next page, so the first pages may add to it.
    assert seen[-1][1] <= seen[1][1] + 1, f"address spaces of ended processes stay: {report}"
    assert seen[-1][0] <= seen[2][0] + 250, f"memory of ended processes stays: {report}"
    return report


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    for name in ("runner", "shim", "scene", "log"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--host-cache", type=Path)
    parser.add_argument("--cache", type=Path, default=ROOT / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e")
    options = parser.parse_args()
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as folder:
        print(verify(options.runner, options.scene, build(folder), options.cache, options.shim, options.log, options.host_cache))
