"""Run an IPA hidden with a kept device state; when a captured frame shows the
expected colour at a point in the selected display profile, click there.

tap_drive.py IPA BUNDLE STATE OUT SECONDS [x,y,r,g,b ...] [--offline]
Use x,y,r,g,b;u,v,r,g,b to require additional reference points before a tap.
Append /end_x,end_y,duration_ms to drag instead. All coordinates are in points.
"""
import argparse
import ctypes
import hashlib
import json
import os
import plistlib
import subprocess
import sys
import threading
import time
from ctypes import wintypes
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tests"))
from verify_text_input import find_picture  # noqa: E402

def points(spec):
    checks = []
    guards, slash, drag = spec.partition("/")
    for p in guards.split(";"):
        x, y, r, g, b = map(int, p.split(","))
        if not all(0 <= c <= 255 for c in (r, g, b)):
            raise argparse.ArgumentTypeError("colour outside RGB range")
        checks.append((x, y, r, g, b))
    if not slash:
        return checks, None
    end_x, end_y, duration = map(int, drag.split(","))
    if not 50 <= duration <= 10000:
        raise argparse.ArgumentTypeError("drag duration must be 50 to 10000 ms")
    return checks, (end_x, end_y, duration)


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


b = ROOT / ".build"
profiles = json.loads((ROOT / "src/display_profiles.json").read_text(encoding="utf8"))["profiles"]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("ipa", type=Path)
parser.add_argument("bundle")
parser.add_argument("state", type=Path)
parser.add_argument("out", type=Path)
parser.add_argument("seconds", type=int)
parser.add_argument("taps", nargs="*", type=points)
parser.add_argument("--runner", type=Path, default=b / "native/Release/ipa-runner.exe")
parser.add_argument("--cache", type=Path, default=b / "dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e")
parser.add_argument("--profile", choices=[k for k in profiles if k != "custom"], default="iphone13")
parser.add_argument("--shim", type=Path, default=b / "native-guest/IPAShim.dylib")
parser.add_argument("--scene-host", type=Path, default=b / "native-guest/SceneHost.app")
parser.add_argument("--landscape", action="store_true")
parser.add_argument("--settings", type=Path, help="JSON of further settings, such as languages, region and time_zone")
parser.add_argument("--frame-timings", action="store_true")
parser.add_argument("--frame-hashes", action="store_true",
                    help="record full displayed RGB digests and center samples in timing.csv (extra GPU readback)")
parser.add_argument("--resources", action="store_true", help="sample host process CPU and memory every 250 ms")
parser.add_argument("--default-adapter", action="store_true",
                    help="use the default DXGI adapter instead of forcing WARP")
parser.add_argument("--sample-threads", action="store_true", help="save the native thread profile")
parser.add_argument("--trace-present", action="store_true", help="trace presentation stages and Metal lock timing")
parser.add_argument("--host-cache", type=Path, default=b / "host-cache")
parser.add_argument("--offline", action="store_true")
parser.add_argument("--photos", type=Path, help="folder of the PC that is the photo library")
parser.add_argument("--photo-access", choices=("ask", "allow", "deny"), default="ask")
parser.add_argument("--trace-slots", action="store_true", help="trace guest render queue imports and retirements")
parser.add_argument("--diag-env", action="append", default=[], metavar="NAME=VALUE", help="diagnostic variable of the guest")
parser.add_argument("--check-bands", type=int, choices=(0, 1, 2), default=0,
                    help="1: compare each divided software drawing with an undivided one, 2: only time it")
parser.add_argument("--trace-commits", action="store_true", help="trace bounded layer commit metadata and plane rejection reasons")
parser.add_argument("--check-damage", action="store_true", help="compare candidate software redraws to full RGBA frames")
parser.add_argument("--interval-ms", type=int, default=1500, help="0 captures every presentation up to --frames")
parser.add_argument("--frames", type=int, default=80)
parser.add_argument("--capture-after-press", type=int, default=0,
                    help="also capture the next 1-120 presentations after the first accepted press")
options = parser.parse_args()
if options.frame_hashes:
    options.frame_timings = True
if options.resources:
    sys.path.insert(0, str(ROOT / "scripts"))
    from probe_apps import runner_sample
width_pt, height_pt = profiles[options.profile][1:3]
if options.landscape:
    width_pt, height_pt = height_pt, width_pt
for checks, drag in options.taps:
    for x, y, *_ in [*checks, *([drag] if drag else [])]:
        if not (0 <= x < width_pt and 0 <= y < height_pt):
            parser.error(f"point {x},{y} outside {width_pt}x{height_pt}")
if options.seconds <= 0 or options.interval_ms < 0 or options.frames <= 0:
    parser.error("positive seconds and frames, non-negative capture interval required")
if not 0 <= options.capture_after_press <= 120 or (options.capture_after_press and not options.taps):
    parser.error("press capture requires a gesture and at most 120 extra frames")
out = options.out.resolve()
out.mkdir(parents=True, exist_ok=True)
if any(out.iterdir()):
    parser.error("use an empty output directory to preserve earlier evidence")
runner, shim, ipa = options.runner.resolve(), options.shim.resolve(), options.ipa.resolve()
seconds = options.seconds
events = []
target = ipa
if ipa.is_dir():
    info = plistlib.loads((ipa / "Info.plist").read_bytes())
    if info["CFBundleIdentifier"] != options.bundle:
        parser.error("app identifier mismatch")
    target = (ipa / info["CFBundleExecutable"]).resolve()
    if target.parent != ipa:
        parser.error("expected an iOS app executable inside the bundle")
scene = options.scene_host.resolve()
evidence = {"runner": digest(runner), "shim": digest(shim), "scene": digest(scene / "SceneHost"),
            "ipa" if ipa.is_file() else "executable": digest(target), "size_pt": [width_pt, height_pt],
            "bundle": options.bundle, "frames": options.frames, "capture_after_press": options.capture_after_press,
            "renderer": "DXGI default" if options.default_adapter else "WARP",
            "sample_threads": options.sample_threads, "trace_present": options.trace_present,
            "frame_hashes": options.frame_hashes, "frame_timings": options.frame_timings,
            "resource_interval_seconds": .25 if options.resources else None,
            "host_cache": str(options.host_cache.resolve()),
            "network": not options.offline, "seconds": seconds, "interval_ms": options.interval_ms,
            "trace_slots": options.trace_slots, "trace_commits": options.trace_commits, "check_damage": options.check_damage,
            "expected_taps": [p for p, _ in options.taps],
            "drags": [d for _, d in options.taps], "events": events}
settings = json.loads(options.settings.read_text(encoding="utf8")) if options.settings else {}
evidence["settings"] = settings
(out / "display.json").write_text(json.dumps({"refresh_hz": 60} | settings | {"profile": options.profile,
                                                       "orientation": "landscape" if options.landscape else "portrait"}))
args = [runner, scene, "--client-app", ipa,
        "--dyld-cache", options.cache.resolve(), "--dyld-start",
        "--launchd-service", "com.apple.frontboard.systemappservices", "--shim", shim,
        "--hidden-window", "--mute-audio", "--frame-summary", "--fast-faults",
        *(["--frame-timings", out / "timing.csv"] if options.frame_timings else []),
        *(["--frame-hashes", "--frame-changes"] if options.frame_hashes else []),
        *(["--profile", out / "threads.bin"] if options.sample_threads else []),
        *(["--diag-env", "IPA_TRACE_RENDER_SLOTS=1"] if options.trace_slots else []),
        *(["--diag-env", "IPA_TRACE_CA_COMMITS=1"] if options.trace_commits else []),
        *(["--diag-env", "IPA_CHECK_SOFTWARE_DAMAGE=1"] if options.check_damage else []),
        *(["--diag-env", f"IPA_CHECK_BANDS={options.check_bands}"] if options.check_bands else []),
        *[word for item in options.diag_env for word in ("--diag-env", item)],
        *([] if options.offline else ["--network"]),
        *(["--photos", str(options.photos.resolve()), "--photo-access", options.photo_access] if options.photos else []),
        "--host-cache", options.host_cache.resolve(), "--device-state", options.state.resolve(), "--display-settings", out / "display.json",
        "--report", out / "run.json", "--exec-timeout-ms", str(seconds * 1000),
        "--capture-frame", out / "frame.bmp", "--capture-frame-count", str(options.frames),
        *(["--capture-after-press", str(options.capture_after_press)] if options.capture_after_press else []),
        *(["--capture-frame-interval-ms", str(options.interval_ms)] if options.interval_ms else []),
        "--", options.bundle]
log = (out / "run.log").open("wb")
env = os.environ.copy()
if options.default_adapter:
    env.pop("IPA_D3D12_WARP", None)
else:
    env["IPA_D3D12_WARP"] = "1"
if options.trace_present:
    env.update(IPA_TRACE_POINTER_STAGES="1", IPA_METAL_LOCK_TIMING="1")
proc = subprocess.Popen([str(a) for a in args], stdout=log, stderr=subprocess.STDOUT,
                        env=env,
                        creationflags=subprocess.CREATE_NO_WINDOW)
start = time.monotonic()
deadline = start + seconds + 30
samples = []
stop_sampling = threading.Event()


def sample_resources():
    # The Popen handle stays open until the final sample. Off the input
    # thread so resource sampling does not delay a gesture mid-drag.
    while True:
        final = stop_sampling.is_set()
        try:
            samples.append(runner_sample(proc, start))
        except OSError as error:
            samples.append({"elapsed_s": time.monotonic() - start, "error": str(error)})
        if final:
            return
        stop_sampling.wait(.25)


def pixel(data, x, y):
    offset = int.from_bytes(data[10:14], "little")
    width = int.from_bytes(data[18:22], "little", signed=True)
    height = int.from_bytes(data[22:26], "little", signed=True)
    bpp = int.from_bytes(data[28:30], "little") // 8
    if data[:2] != b"BM" or width <= 0 or height == 0 or bpp != 4 or width * height_pt != abs(height) * width_pt:
        raise ValueError("unexpected capture dimensions")
    px, py = min(width-1, round(x * width / width_pt)), min(abs(height)-1, round(y * abs(height) / height_pt))
    row = py if height < 0 else abs(height) - 1 - py
    stride = (width * bpp + 3) & ~3
    if offset < 54 or len(data) < offset + abs(height) * stride:
        raise ValueError("incomplete bitmap")
    at = offset + row * stride + px * bpp
    return data[at + 2], data[at + 1], data[at]


def latest():
    def number(p):
        return int(p.stem.split("-")[-1]) if "-" in p.stem else 1
    return max(out.glob("frame*.bmp"), key=number, default=None)


def matches(frame, checks):
    try:
        data = frame.read_bytes()
        return all(all(abs(a - b) <= 24 for a, b in zip(pixel(data, x, y), rgb))
                   for x, y, *rgb in checks)
    except (OSError, ValueError):
        return False


sampler = None
try:
    if options.resources:
        sampler = threading.Thread(target=sample_resources)
        sampler.start()
    previous = None
    for checks, drag in options.taps:
        x, y = checks[0][:2]
        while proc.poll() is None and time.monotonic() < deadline:
            frame = latest()
            if frame and frame != previous and matches(frame, checks):
                user32, handle = find_picture(proc.pid, deadline)
                time.sleep(1.0)
                frame = latest()
                if proc.poll() is None and frame and frame != previous and matches(frame, checks):
                    break
            time.sleep(0.3)
        else:
            print(f"no match for tap {x},{y}", flush=True)
            break
        hwnd = wintypes.HWND(handle)
        owner, area = wintypes.DWORD(), wintypes.RECT()
        user32.GetWindowThreadProcessId(hwnd, ctypes.byref(owner))
        if (owner.value != proc.pid or not user32.GetClientRect(hwnd, ctypes.byref(area))
                or area.right <= 0 or area.bottom <= 0):
            raise RuntimeError("runner picture unavailable")
        if user32.IsWindowVisible(hwnd) or abs(area.right * height_pt - area.bottom * width_pt) > width_pt + height_pt:
            raise RuntimeError("expected a hidden picture with the requested aspect ratio")

        def post(message, u, v):
            pos = (min(area.bottom-1, round(v * area.bottom / height_pt)) << 16 |
                   min(area.right-1, round(u * area.right / width_pt)))
            if not user32.PostMessageW(hwnd, message, int(message != 0x202), pos):
                raise ctypes.WinError(ctypes.get_last_error())

        pressed = time.monotonic()
        post(0x201, x, y)
        if drag:
            end_x, end_y, duration = drag
            steps = max(1, round(duration * 60 / 1000))
            for step in range(1, steps + 1):
                fraction = step / steps
                time.sleep(max(0, pressed + duration / 1000 * fraction - time.monotonic()))
                post(0x200, x + (end_x-x)*fraction, y + (end_y-y)*fraction)
            time.sleep(0.08)
        else:
            end_x, end_y = x, y
            time.sleep(0.08)
        post(0x202, end_x, end_y)
        previous = frame
        events.append({"x": x, "y": y, "before": frame.name, "pressed": pressed - start,
                       "pressed_qpc_us": round(pressed * 1_000_000),
                       "end": [end_x, end_y], "elapsed": time.monotonic() - start})
        print(f"posted {x},{y} after {frame.name}", flush=True)
    proc.wait(timeout=max(1, deadline - time.monotonic()))
finally:
    host_timeout = proc.poll() is None
    if host_timeout:
        proc.kill()
        proc.wait()
    log.close()
    if sampler and sampler.ident is not None:
        stop_sampling.set()
        sampler.join()
        cpu = samples[-1].get("cpu_100ns") if samples else None
        (out / "resources.json").write_text(json.dumps({
            "samples": samples, "host_timeout": host_timeout,
            "final_cpu_s": None if cpu is None else cpu / 1e7}, indent=2), encoding="utf8")
    evidence.update(exit=proc.returncode, captured=len(list(out.glob("frame*.bmp"))))
    (out / "events.json").write_text(json.dumps(evidence, indent=2), encoding="utf8")
print("exit", proc.returncode, "captures", evidence["captured"])
if proc.returncode not in (0, 124) or len(events) != len(options.taps):
    sys.exit(1)
