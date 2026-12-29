"""A list that the wheel or the button of the mouse moves at one speed has to move by the same way at each refresh."""
import argparse
from bisect import bisect_right
import ctypes
import json
from pathlib import Path

from timing_check import TimingMiss
import re
import statistics
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / "scripts"), str(ROOT / "tests")]
from verify_window_keyboard import HEIGHT, WIDTH, Window  # noqa: E402


def build():
    from build_native_dyld_sample import build_system_sample
    return build_system_sample("NativeEvenScrolling", "even_scrolling.m", "-fobjc-arc", *(
        word for name in ("Foundation", "UIKit", "QuartzCore", "CoreGraphics") for word in ("-framework", name)))


def evenness(steps, refresh):
    """How much the way of a step differs from those beside it, as a part of the average way."""
    ways = [(b[1] - a[1]) / max(1, round((b[0] - a[0]) * refresh)) for a, b in zip(steps, steps[1:])]
    if len(ways) < 20:
        raise RuntimeError(f"the list moved in {len(steps)} steps only")
    average = statistics.mean(map(abs, ways))
    return {"steps": len(steps), "points": round(average, 2),
            "uneven": round(statistics.mean(abs(b - (a + c) / 2) for a, b, c in zip(ways, ways[1:], ways[2:])) / average, 3)}


def pacing(frames, refresh):
    """Compare only three consecutive single-refresh moves. Count gaps separately."""
    gaps = [round((b[0] - a[0]) * refresh) for a, b in zip(frames, frames[1:])]
    moves = [b[1] - a[1] if gap == 1 else None for a, b, gap in zip(frames, frames[1:], gaps)]
    triples = [(b, (a+c)/2) for a, b, c in zip(moves, moves[1:], moves[2:]) if None not in (a, b, c)]
    bad = sum(abs(b - mean) > .30 * abs(mean) for b, mean in triples)
    return {"frames": len(frames), "dropped": sum(max(0, gap - 1) for gap in gaps),
            "outliers": bad, "compared": len(triples), "ratio": round(bad / len(triples), 4) if triples else None}


def traced_pacing(log, refresh):
    # Use the first contact only: a long wheel gesture lifts and starts over.
    # Exclude the initial slop and the release, but keep stationary ticks.
    phases = re.findall(r"^phase (\d+) ([\d.]+)", log, re.M)
    if len(phases) < 2 or phases[0][0] != "0" or phases[1][0] not in ("3", "4"):
        raise RuntimeError(f"incomplete contact: {phases}")
    start, end = float(phases[0][1]) + .2, float(phases[1][1]) - .06
    ticks = [(float(t), float(y)) for t, now, y in re.findall(r"^tick ([\d.]+) [\d.]+ ([\d.]+) ([\d.]+) 1", log, re.M)
             if start <= float(now) <= end]
    # Estimate the position in each drawable from the last completed move at composition.
    moves = [(float(t), float(y)) for t, y in re.findall(
        r"^moved [\d.]+ \d+ ([\d.]+) [\d.]+ [-\d.]+ ([\d.]+)", log, re.M)]
    times = [t for t, _ in moves]
    pictures = []
    for composed, shown in re.findall(r"composed=([\d.]+) due=[\d.]+ shown=([\d.]+)", log):
        i = bisect_right(times, float(composed))
        if i and start <= float(composed) <= end:
            pictures.append((float(shown), moves[i-1][1]))
    if not ticks or not pictures:
        raise RuntimeError("missing tracking or presentation trace")
    return {"ticks": pacing(ticks, refresh), "shown": pacing(sorted(pictures), refresh)}


def scroll(w, refresh, *, measure=False):
    def tracked(start):
        return [(float(t), float(y)) for t, y, down in re.findall(r"^at ([\d.]+) ([\d.]+) (\d)", w.text()[start:], re.M) if down == "1"]

    result, start, begin = {}, len(w.text()), time.monotonic()
    wheel_posts, drag_posts = [], []
    for i in range(40):
        w.wheel(WIDTH / 2, HEIGHT / 2, -1)
        wheel_posts.append(time.monotonic())
        time.sleep(max(0, begin + 0.06 * (i + 1) - time.monotonic()))
    time.sleep(1.5)
    result["wheel"] = evenness(tracked(start)[20:-20], refresh)
    if measure:
        result["wheel"].update(traced_pacing(w.text()[start:], refresh))
    # A mouse of 125 reports in a second.
    at = lambda y: min(w.height - 1, round(y * w.height / HEIGHT)) << 16 | w.width // 2
    start = len(w.text())
    w.post(w.picture, 0x201, 1, at(800))
    begin = time.monotonic()
    for i in range(1, 151):
        due = begin + i / 125
        time.sleep(max(0, due - time.monotonic()))
        # Do not send a burst of simultaneous mouse reports to make up
        # for a missed sampling interval in this Python process.
        late = time.monotonic() - due
        if late >= 1 / 125:
            begin += late
        w.post(w.picture, 0x200, 1, at(800 - 700 * i / 150))
        drag_posts.append(time.monotonic())
    w.post(w.picture, 0x202, 0, at(100))
    time.sleep(0.5)
    result["drag"] = evenness(tracked(start)[5:-3], refresh)
    if measure:
        result["drag"].update(traced_pacing(w.text()[start:], refresh))
    moves = [(float(t), int(n)) for t, n in re.findall(r"^moved ([\d.]+) (\d+)", w.text()[start:], re.M)]
    refreshes = len({int(t * refresh) for t, _ in moves})
    result["touches"] = {"events": len(moves), "moves": sum(n for _, n in moves), "refreshes": refreshes}
    # The injected mouse and the guest sample grid have different clocks
    # and rates. Preserve the stimulus alongside the guest's observations.
    result["posted_ms"] = {name: [round((t - posts[0]) * 1000, 3) for t in posts]
                           for name, posts in (("wheel", wheel_posts), ("drag", drag_posts))}
    return result


def check_scroll(result):
    # UIKit gives an App the touches of one refresh together.
    touches = result["touches"]
    if touches["events"] > touches["refreshes"] * 1.15 or touches["moves"] < 140:
        raise AssertionError(result)
    if not (result["wheel"]["uneven"] <= 0.18 and result["drag"]["uneven"] <= 0.18):
        raise TimingMiss(result)
    return result


def verify(runner, scene, app, cache, shim, log, *, refresh=60, seconds=60, profile="iphone13", orientation="portrait",
           host_cache=None, trace=False, busy_ms=0, busy_every=5, unlock=False):
    ctypes.windll.winmm.timeBeginPeriod(1)
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp, Path(log).open("wb") as output:
        settings = Path(tmp) / "display.json"
        settings.write_text(json.dumps({"profile": profile, "orientation": orientation, "refresh_hz": refresh, "unlock_frame_rate": unlock}), encoding="utf8")
        options = ["--host-cache", host_cache] if host_cache else []
        if busy_ms:
            if not 8 <= busy_ms <= 25 or busy_every < 1:
                raise ValueError("expected 8..25 ms and a positive callback count")
            options += ["--diag-env", f"IPA_EVEN_BUSY={busy_every},{busy_ms}"]
        if trace or busy_ms:
            options += ["--diag-env", "IPA_TRACE_GPU_WINDOWS=1"]
        process = subprocess.Popen([str(v) for v in (
            Path(runner).resolve(), scene, "--client-app", app, "--dyld-cache", cache, "--dyld-start", "--launchd-service",
            "com.apple.frontboard.systemappservices", "--shim", shim, "--hidden-window", "--mute-audio", "--device-state", Path(tmp) / "device",
            "--display-settings", settings, "--exec-timeout-ms", seconds * 1000, *options, "--", "dev.ipaworkbench.native.nativeevenscrolling")],
            stdout=output, stderr=subprocess.STDOUT, creationflags=0x08000000 | subprocess.ABOVE_NORMAL_PRIORITY_CLASS)
        try:
            w = Window(process, log, time.monotonic() + seconds)
            w.wait(r"^even list ready", 40)
            time.sleep(1.5)
            if busy_ms and f"busy {busy_every} {busy_ms}" not in w.text():
                raise RuntimeError("sample did not enable main thread load")
            result = scroll(w, refresh, measure=bool(busy_ms))
        finally:
            process.kill()
            process.wait(timeout=10)
            ctypes.windll.winmm.timeEndPeriod(1)
    return check_scroll(result)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ("runner", "shim", "scene"):
        parser.add_argument("--" + key, type=Path, required=True)
    parser.add_argument("--cache", type=Path, default=ROOT / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e")
    parser.add_argument("--log", type=Path, required=True)
    parser.add_argument("--refresh", type=int, default=60)
    parser.add_argument("--profile", choices=("iphone13", "ipad"), default="iphone13")
    parser.add_argument("--orientation", choices=("portrait", "landscape"), default="portrait")
    parser.add_argument("--host-cache", type=Path)
    parser.add_argument("--trace", action="store_true", help="Log touches, display link callbacks and drawable presentation times")
    parser.add_argument("--busy-ms", type=int, default=0, help="Occupy the main thread for 8..25 ms and measure pacing")
    parser.add_argument("--busy-every", type=int, default=5, help="Number of tracking callbacks between stalls")
    parser.add_argument("--unlock", action="store_true")
    args = parser.parse_args()
    print(json.dumps(verify(args.runner, args.scene, build(), args.cache, args.shim, args.log, refresh=args.refresh,
                            profile=args.profile, orientation=args.orientation, host_cache=args.host_cache, trace=args.trace,
                            busy_ms=args.busy_ms, busy_every=args.busy_every, unlock=args.unlock)))
