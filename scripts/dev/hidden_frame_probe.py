"""Drive an owned hidden runner window and retain only its latest captured frame.

The JSON config supplies argv and an output directory. While running, append
{"id":..., "x":0..1, "y":0..1} to actions.json to post a click to that
runner's picture window. No foreground window or desktop input is used.
"""
import ctypes
from ctypes import wintypes
import json
from pathlib import Path
import struct
import subprocess
import sys
import time
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tests"))
from bench_game import window_of


def png_from_bmp(source, target):
    data = source.read_bytes()
    offset = struct.unpack_from("<I", data, 10)[0]
    width, height, planes, bits = struct.unpack_from("<iiHH", data, 18)
    if planes != 1 or bits != 32 or not width or not height:
        raise ValueError("expected uncompressed 32-bit runner bitmap")
    rows = abs(height)
    if len(data) < offset + width * rows * 4:
        return False  # Capture writer has not closed the file yet.
    pixels = data[offset:offset + width * rows * 4]
    rgb = bytearray(width * rows * 3)
    rgb[0::3], rgb[1::3], rgb[2::3] = pixels[2::4], pixels[1::4], pixels[0::4]
    scan = []
    for y in range(rows):
        row = rows - 1 - y if height > 0 else y
        scan.append(b"\0" + rgb[row * width * 3:(row + 1) * width * 3])
    def chunk(kind, contents):
        return struct.pack(">I", len(contents)) + kind + contents + struct.pack(">I", zlib.crc32(kind + contents))
    target.write_bytes(b"\x89PNG\r\n\x1a\n" +
                       chunk(b"IHDR", struct.pack(">IIBBBBB", width, rows, 8, 2, 0, 0, 0)) +
                       chunk(b"IDAT", zlib.compress(b"".join(scan))) + chunk(b"IEND", b""))
    return True


def main():
    config = json.loads(Path(sys.argv[1]).read_text(encoding="utf8"))
    folder = Path(config["directory"])
    folder.mkdir(parents=True, exist_ok=True)
    done = set()
    with (folder / "run.log").open("wb") as log:
        process = subprocess.Popen(config["argv"], stdout=log, stderr=subprocess.STDOUT,
                                   creationflags=subprocess.CREATE_NO_WINDOW)
        (folder / "pid.txt").write_text(str(process.pid))
        deadline = time.monotonic() + config.get("seconds", 600) + 45
        try:
            while process.poll() is None and time.monotonic() < deadline:
                for frame in sorted(folder.glob("frame*.bmp"), key=lambda p: p.stat().st_mtime):
                    try:
                        if png_from_bmp(frame, folder / "latest.png"):
                            frame.unlink()
                    except (OSError, ValueError, struct.error):
                        pass
                plan = folder / "actions.json"
                if plan.exists():
                    try:
                        actions = json.loads(plan.read_text(encoding="utf8"))
                    except (OSError, ValueError):
                        actions = []
                    for action in actions:
                        if action["id"] in done:
                            continue
                        api, handle = window_of(process.pid)
                        if not handle:
                            continue
                        area = wintypes.RECT()
                        if not api.GetClientRect(handle, ctypes.byref(area)):
                            raise ctypes.WinError(ctypes.get_last_error())
                        x, y = action["x"], action["y"]
                        if not (0 <= x <= 1 and 0 <= y <= 1):
                            raise ValueError("click outside owned picture")
                        position = round(x * area.right) | round(y * area.bottom) << 16
                        for message, buttons in ((0x201, 1), (0x202, 0)):
                            if not api.PostMessageW(handle, message, buttons, position):
                                raise ctypes.WinError(ctypes.get_last_error())
                            time.sleep(.12)
                        done.add(action["id"])
                        with (folder / "actions-done.jsonl").open("a", encoding="utf8") as output:
                            output.write(json.dumps({**action, "at": time.time()}) + "\n")
                time.sleep(.4)
            if process.poll() is None:
                api, handle = window_of(process.pid)
                if handle:
                    parent = api.GetParent
                    parent.argtypes, parent.restype = [wintypes.HWND], wintypes.HWND
                    api.PostMessageW(parent(handle), 0x10, 0, 0)
                process.wait(timeout=15)
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=15)
    print(f"runner exited {process.returncode}; clicks {len(done)}", flush=True)


if __name__ == "__main__":
    main()
