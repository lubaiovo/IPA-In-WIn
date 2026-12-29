"""The window of an App opens when the App has a scene, before its first frame, and shows its icon meanwhile; a finger put
on it during the launch is not kept for the App. Only a cold launch shows the preparation hint."""
import ctypes
import json
import re
import struct
import subprocess
import sys
import tempfile
import time
import zlib
from ctypes import wintypes
from pathlib import Path

from timing_check import TimingMiss

from verify_window_keyboard import HWHEEL, WHEEL, Window

DOWN, UP = 0x201, 0x202


def icon(path):
    """One 32 x 32 picture, as Windows reads it from a file."""
    pixels = bytes([40, 120, 230, 255]) * (32 * 32)
    image = struct.pack("<IiiHHIIiiII", 40, 32, 64, 1, 32, 0, len(pixels), 0, 0, 0, 0) + pixels + bytes(4 * 32)
    path.write_bytes(struct.pack("<HHH", 0, 1, 1) + struct.pack("<BBBBHHII", 32, 32, 0, 0, 1, 32, len(image), 22) + image)


def tap(w):
    at = (w.height // 2) << 16 | (w.width // 2)
    w.post(w.picture, DOWN, 1, at)
    time.sleep(0.08)
    w.post(w.picture, UP, 0, at)


def scroll_frame(w):
    # The frame with keyboard focus can receive the wheel over its child.
    point = wintypes.POINT(w.width // 2, w.height // 2)
    assert w.user.ClientToScreen(wintypes.HWND(w.picture), ctypes.byref(point))
    at = (point.y & 0xffff) << 16 | (point.x & 0xffff)
    for message in (WHEEL, HWHEEL):
        w.post(w.frame, message, 120 << 16, at)


def show_outside(w):
    """Windows 10 gives a window that is not shown an empty part to paint, for PrintWindow too. So show this one, outside
    of every screen, without the focus and without a button in the task bar."""
    user, tool_window, outside = w.user, 0x80, 32000
    user.GetWindowLongW.argtypes = [wintypes.HWND, ctypes.c_int]
    user.SetWindowLongW.argtypes = [wintypes.HWND, ctypes.c_int, ctypes.c_long]
    user.SetWindowPos.argtypes = [wintypes.HWND, wintypes.HWND] + [ctypes.c_int] * 4 + [wintypes.UINT]
    user.SetWindowLongW(w.frame, -20, user.GetWindowLongW(w.frame, -20) | tool_window)
    # NOSIZE | NOZORDER | NOACTIVATE | SHOWWINDOW
    assert user.SetWindowPos(w.frame, None, -outside, -outside, 0, 0, 0x1 | 0x4 | 0x10 | 0x40), "cannot show the window"


def paint(w):
    """Have the window print itself, which draws the same picture."""
    user, gdi = w.user, ctypes.WinDLL("gdi32")
    user.GetDC.restype = gdi.CreateCompatibleDC.restype = wintypes.HDC
    gdi.CreateCompatibleBitmap.restype = wintypes.HBITMAP
    gdi.CreateCompatibleDC.argtypes = [wintypes.HDC]
    gdi.CreateCompatibleBitmap.argtypes = [wintypes.HDC, ctypes.c_int, ctypes.c_int]
    gdi.SelectObject.argtypes = [wintypes.HDC, wintypes.HANDLE]
    gdi.SelectObject.restype = wintypes.HANDLE
    gdi.GetDIBits.argtypes = [wintypes.HDC, wintypes.HBITMAP, wintypes.UINT, wintypes.UINT, ctypes.c_void_p, ctypes.c_void_p, wintypes.UINT]
    gdi.DeleteObject.argtypes = [wintypes.HANDLE]
    gdi.DeleteDC.argtypes = [wintypes.HDC]
    user.ReleaseDC.argtypes = [wintypes.HWND, wintypes.HDC]
    user.PrintWindow.argtypes = [wintypes.HWND, wintypes.HDC, wintypes.UINT]
    screen = user.GetDC(None)
    memory = gdi.CreateCompatibleDC(screen)
    bitmap = gdi.CreateCompatibleBitmap(screen, w.width, w.height)
    try:
        old = gdi.SelectObject(memory, bitmap)
        printed = user.PrintWindow(w.picture, memory, 1)
        gdi.SelectObject(memory, old)
        assert printed, "PrintWindow failed"
        info = struct.pack("<IiiHHIIiiII", 40, w.width, -w.height, 1, 32, 0, 0, 0, 0, 0, 0)
        data = ctypes.create_string_buffer(w.width * w.height * 4)
        assert gdi.GetDIBits(memory, bitmap, 0, w.height, data, ctypes.create_string_buffer(info), 0) == w.height
        return data.raw
    finally:
        gdi.DeleteObject(bitmap)
        gdi.DeleteDC(memory)
        user.ReleaseDC(None, screen)


def screenshot(path, w, pixels):
    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))
    rgb = bytearray(w.width * w.height * 3)
    rgb[0::3], rgb[1::3], rgb[2::3] = pixels[2::4], pixels[1::4], pixels[0::4]
    stride = w.width * 3
    rows = b"".join(b"\0" + rgb[i:i + stride] for i in range(0, len(rgb), stride))
    path.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w.width, w.height, 8, 2, 0, 0, 0)) +
                     chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))


def progress(w, pixels):
    """Look below the orange icon for two separate bands of ink, the caption and the thin track."""
    width = w.width
    center = (w.height // 2 * width + width // 2) * 4
    # Windows scales the icon with an alpha channel, which rounds: 38, 118, 228 on Windows 10.
    assert all(abs(got - drawn) <= 4 for got, drawn in zip(pixels[center:center + 3], (40, 120, 230))), "missing icon"
    blue = pixels[0::4]
    start = (w.height + min(width, w.height) // 4) // 2 + 1
    rows = [y for y in range(start, w.height) if any(blue[y * width:(y + 1) * width])]
    if not rows:
        return 0
    gaps = [i for i in range(1, len(rows)) if rows[i] > rows[i - 1] + 1]
    assert gaps and gaps[-1] >= 5, f"missing caption above the track: {rows}"
    track = max((blue[y * width:(y + 1) * width] for y in rows[gaps[-1]:]), key=sum)
    filled = sum(value > 160 for value in track)
    assert 0 < filled < sum(value > 0 for value in track), "missing partial fill"
    return filled


def verify(runner, scene, app, cache, shim, log, *, seconds=60):
    log = Path(log)
    with tempfile.TemporaryDirectory(dir=log.parent, ignore_cleanup_errors=True) as host:
        cold = launch(runner, scene, app, cache, shim, log, host, True, seconds)
        hot = launch(runner, scene, app, cache, shim, log.with_suffix(".hot.log"), host, False, seconds)
        return {"cold": cold, "hot": hot}


def launch(runner, scene, app, cache, shim, log, host, cold, seconds):
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp:
        settings, picture = Path(tmp) / "display.json", Path(tmp) / "app.ico"
        settings.write_text(json.dumps({"profile": "iphone13", "orientation": "portrait", "languages": ["zh-Hans", "en"], "region": "CN"}), encoding="utf8")
        icon(picture)
        with Path(log).open("wb") as file:
            process = subprocess.Popen([str(v) for v in (
                runner, scene, "--client-app", app, "--dyld-cache", cache, "--dyld-start", "--launchd-service",
                "com.apple.frontboard.systemappservices", "--shim", shim, "--hidden-window", "--mute-audio", "--frame-summary",
                "--fast-faults", "--host-cache", host,
                "--window-icon", picture, "--device-state", Path(tmp) / "device", "--display-settings", settings,
                "--exec-timeout-ms", seconds * 1000, "--", "dev.ipaworkbench.native.nativeslowlaunch")],
                stdout=file, stderr=subprocess.STDOUT, creationflags=0x08000000)
        try:
            w = Window(process, log, time.monotonic() + seconds, launched=False)
            opened = time.monotonic()
            before = w.text()
            assert "[frame-first]" not in before and "launched" not in before, "the window opened only with the first frame"
            w.wait(r"^window made")  # the scene may precede the guest's pointer subscription
            show_outside(w)
            scroll_frame(w)
            tap(w)  # nothing is there to touch yet
            initial = progress(w, paint(w))
            if time.monotonic() - opened < .5:
                assert initial == 0, "preparation flashed on opening"
            shown = w.wait(r"^\[window\] launch screen (\d+) x (\d+), icon (\w+)")
            assert shown[3] == "shown" and int(shown[1]) == w.width and int(shown[2]) == w.height, shown[0]
            # Both launches sleep for 2.5 s. The timer must update even without WM_PAINT.
            time.sleep(1.1)
            first = progress(w, paint(w))
            time.sleep(.55)
            pixels = paint(w)
            screenshot(log.with_suffix(".png"), w, pixels)
            last = progress(w, pixels)
            if cold:
                assert 0 < first < last, f"preparation did not advance: {first}, {last}"
                # Exercise the interval between fit_drawable and the first present.
                w.user.SendMessageW.argtypes = [wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM]
                assert w.user.SendMessageW(w.picture, 0x8001, w.width, w.height) == 1
                assert w.user.GetPropW(w.picture, "IPAWorkbench.Launching"), "fit alone enabled input"
                tap(w)
            else:
                # Leave the warm launch on its natural path all the way to the first frame.
                assert initial == first == last == 0, "preparation on a warm launch"
            w.wait(r"^launched")
            w.wait(r"^\[frame-first\]")
            assert not w.user.GetPropW(w.picture, "IPAWorkbench.Launching"), "first frame left input blocked"
            early = round(time.monotonic() - opened, 2)
            time.sleep(1)
            assert "tapped" not in w.text(), "a finger of the launch reached the App"
            tap(w)
            w.wait(r"^tapped")
            assert ("[window] preparing" in w.text()) == cold
            w.post(w.frame, 0x10, 0, 0)  # WM_CLOSE: let the runner save this App's translations
            assert process.wait(timeout=20) == 0, "runner failed at close"
            counts = re.search(r"\[translations\] (\d+) compiled, (\d+) of .* \(dev\.ipaworkbench\.native\.nativeslowlaunch\)", w.text())
            assert counts, "missing translation statistics for the App"
            compiled, reused = map(int, counts.groups())
            assert (compiled > reused if cold else reused > compiled), counts[0]
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()
    if early < 2:
        raise TimingMiss({"window_before_first_frame_seconds": early})
    return {"window_before_first_frame_seconds": early, "fill_pixels": [first, last],
            "compiled": compiled, "reused": reused}


def build(output_dir=None):
    root = Path(__file__).resolve().parents[1]
    sys.path[:0] = [str(root / "scripts")]
    from build_native_dyld_sample import build_system_sample, entitle
    return entitle(build_system_sample("NativeSlowLaunch", "slow_launch.m", *"-framework UIKit -framework Foundation -lobjc -fobjc-arc".split(),
                                       **({"output_dir": output_dir} if output_dir else {})), "dev.ipaworkbench.native.nativeslowlaunch")


if __name__ == "__main__":
    import argparse
    root = Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", type=Path, required=True)
    parser.add_argument("--shim", type=Path, required=True)
    parser.add_argument("--scene", type=Path, required=True)
    parser.add_argument("--cache", type=Path, default=root / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e")
    parser.add_argument("--out", type=Path, required=True, help="a new folder")
    args = parser.parse_args()
    args.out.mkdir(parents=True)
    print(json.dumps(verify(args.runner, args.scene, build(args.out.resolve()), args.cache,
                            args.shim, args.out / "run.log"), ensure_ascii=False, indent=1))
