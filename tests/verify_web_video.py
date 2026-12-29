"""Play the same loopback AVC clip via AVPlayerLayer or a real tap in WKWebView."""
import argparse
import csv
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import plistlib
import re
import struct
import subprocess
import sys
import threading

from fixture_avc import movie

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from build_native_dyld_sample import build_system_sample
from probe_apps import observed_adapters, service_shutdown

PAGE = b"""<!doctype html><meta name="viewport" content="width=device-width,initial-scale=1">
<style>
body {margin:0;background:#808080}
video,button {position:fixed;left:0;top:0;width:100vw;height:100vh}
button {background:#0040c0;color:white}
</style>
<video playsinline muted preload="none"></video><button>Play</button>
<script>
const video=document.querySelector('video'),button=document.querySelector('button');
const send=s=>window.webkit.messageHandlers.interaction.postMessage(s);
const report=s=>send(s+' '+video.currentTime.toFixed(3)+' '+video.readyState+' '+video.videoWidth+'x'+video.videoHeight);
video.onerror=()=>report('failure media '+video.error.code);
for(const e of ['loadedmetadata','play','playing','pause','waiting','stalled','timeupdate','ended'])
    video.addEventListener(e,()=>report(e));
button.onclick=()=>{
    button.remove();
    report('clicked');
    video.src='/clip.mp4';
    video.play().catch(e=>report('failure play '+e.name));
};
report('ready');
</script>"""

CONTROLS = b"""
let pausedAt=null;
video.addEventListener('timeupdate',()=>{
    if (pausedAt!==null || video.currentTime<0.75) return;
    pausedAt=video.currentTime;
    video.pause();
    report('held');
    button.textContent='Resume';
    button.style.cssText='height:100px;background:#e08020';
    button.onclick=()=>{
        if (!video.paused || Math.abs(video.currentTime-pausedAt)>0.05)
            return report('failure advanced while paused');
        report('resumed');
        button.remove();
        video.play().catch(e=>report('failure resume '+e.name));
    };
    document.body.appendChild(button);
});
video.addEventListener('ended',()=>{
    video.remove();
    document.body.style.background='#804080';
    report('removed');
});
"""


def byte_range(header, size):
    """Return inclusive endpoints for a single bytes range, or None for 416."""
    match = re.fullmatch(r"bytes=(\d*)-(\d*)", header.strip(), re.I)
    if not match or not any(match.groups()):
        return None
    left, right = match.groups()
    if not left:
        start, end = max(0, size - int(right)), size - 1
    else:
        start = int(left)
        end = min(size - 1, int(right)) if right else size - 1
    return (start, end) if start <= end else None


def handler(clip, calls, page=PAGE):
    class Page(BaseHTTPRequestHandler):
        def send_media(self, head=False):
            if self.path == "/":
                data, kind = page, "text/html"
            elif self.path == ("/clip.mov" if clip[8:12] == b"qt  " else "/clip.mp4"):
                data, kind = clip, "video/quicktime" if self.path.endswith(".mov") else "video/mp4"
            else:
                self.send_error(404)
                return
            size = len(data)
            header = self.headers.get("Range") if not head else None
            bounds = byte_range(header, size) if header else (0, size - 1)
            code = 416 if not bounds else (206 if header else 200)
            calls.append(dict(method=self.command, path=self.path, range=header, bounds=bounds, code=code))
            self.send_response(code)
            self.send_header("Content-Type", kind)
            self.send_header("Accept-Ranges", "bytes")
            self.send_header("Cache-Control", "no-store")
            if not bounds:
                self.send_header("Content-Range", f"bytes */{size}")
                data = b""
            elif header:
                start, end = bounds
                self.send_header("Content-Range", f"bytes {start}-{end}/{size}")
                data = data[start:end + 1]
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            if not head:
                try:
                    self.wfile.write(data)
                except (ConnectionResetError, BrokenPipeError, ConnectionAbortedError):
                    pass  # Seeking may abandon a previous range.

        def do_GET(self):
            self.send_media()

        def do_HEAD(self):
            self.send_media(head=True)

        def log_message(self, *_):
            pass

    return Page


def inspect_frames(folder, profile="iphone13"):
    catalog = json.loads((ROOT / "src/display_profiles.json").read_text(encoding="utf8"))
    _, w, h, scale = catalog["profiles"][profile]
    width, height = w * scale, h * scale
    def sequence(path):
        return int(path.stem.split("-")[-1]) if "-" in path.stem else 1

    frames, colors = [], []
    for path in sorted(folder.glob("frame*.bmp"), key=sequence):
        with path.open("rb") as f:
            header = f.read(54)
            if (header[:2] != b"BM" or struct.unpack_from("<ii", header, 18) != (width, -height)
                    or struct.unpack_from("<H", header, 28)[0] != 32):
                raise RuntimeError(f"unexpected capture {path}")
            offset = struct.unpack_from("<I", header, 10)[0]

            def pixel(x, y):
                f.seek(offset + (y * width + x) * 4)
                b, g, r, a = f.read(4)
                return [r, g, b, a]

            samples = [pixel(width // 2 + i * (width // 4), height // 2 + j * (width // 4))
                       for i in (-1, 0, 1) for j in (-1, 0, 1)]
            frames.append(dict(name=path.name, pixels=samples, margin=pixel(width // 6, height // 5)))
            for channel, color in enumerate("RGB"):
                if all(rgb[channel] >= 205 and max(rgb[(channel+1)%3], rgb[(channel+2)%3]) < 80
                       and rgb[3] == 255 for rgb in samples):
                    if not colors or colors[-1] != color:
                        colors.append(color)
    return frames, "".join(colors)


def check_video_extent(frames, timings, presented):
    """The square fixture stays centered at full width throughout playback.

    The Play button is blue, so begin at the first red sample, including
    partially covered frames. Check all subsequent presentations, even if
    the decoder supplies no new image during a geometry update.
    """
    rows = list(csv.DictReader(timings.splitlines()))
    expected = ["frame.bmp" if i == 1 else f"frame-{i}.bmp" for i in range(1, presented+1)]
    if (not presented or [f["name"] for f in frames] != expected or len(rows) != presented
            or any(r["captured"] != "1" or int(r["frame"]) != i for i, r in enumerate(rows, 1))):
        return False, ["incomplete presentation readback"]
    failures = []
    started = False
    for frame in frames:
        pixels = frame["pixels"]
        def matches(rgb, channel):
            return (rgb[channel] >= 205 and rgb[3] == 255 and
                    max(rgb[(channel+1)%3], rgb[(channel+2)%3]) < 80)
        started |= any(matches(rgb, 0) for rgb in pixels)
        if started and (len(pixels) != 9 or not any(
                all(matches(rgb, channel) for rgb in pixels) for channel in range(3))):
            failures.append(frame["name"])
    return started and not failures, failures


def sound_stats(log, speaker, timings, frames):
    """Measure the active sine in HAL cycles, before host muting/priming.

    Exactly nonzero float samples include the filter tail after playback
    (e.g. peak 0.000338). Use -40 dBFS for our -12 dBFS PCM fixture.
    Times are cycle boundaries, not individual samples or speaker latency.
    """
    cycles = []
    for line in log.splitlines():
        if "[audio-cycle] uid=Speaker " not in line:
            continue
        fields = dict(re.findall(r"(\w+)=(\d+)", line.split("[audio-cycle] uid=Speaker ")[1]))
        if set(fields) != {"sample", "ticks", "now", "frames", "nonzero", "rising", "peak_ppm", "dropped", "refills"}:
            raise ValueError("malformed audio-cycle record")
        cycles.append({k: int(v) for k, v in fields.items()})
    active = [i for i, c in enumerate(cycles) if c["peak_ppm"] >= 10000]
    segments = []
    previous = -2
    for i in active:
        c = cycles[i]
        if previous + 1 != i:
            segments.append(dict(start_us=c["ticks"] / 24, frames=0, rising=0))
        s = segments[-1]
        s["frames"] += c["frames"]
        s["rising"] += c["rising"]
        s["end_us"] = c["ticks"] / 24 + c["frames"] * 1e6 / 48000
        previous = i
    for s in segments:
        s["hz"] = s["rising"] * 48000 / s["frames"]
    seconds = sum(s["frames"] for s in segments) / 48000
    jumps = [i for i in range(1, len(cycles))
             if cycles[i]["sample"] != cycles[i-1]["sample"] + cycles[i-1]["frames"]]
    missing = [i for i in jumps if active and active[0] < i <= active[-1]]
    complete = bool(cycles) and all(sum(c[k] for c in cycles) == speaker.get(field)
                                   for k, field in (("frames", "delivered_frames"),
                                                    ("nonzero", "non_silent_frames"), ("rising", "rising_crossings")))
    captures = {int(row["frame"]): int(row["dxgi_present_us"]) for row in csv.DictReader(timings.splitlines())
                if row["captured"] == "1"}
    # The runner also writes the last presentation when it was not due for a capture.
    shown = [(f, captures[n]) for f in frames
             if (n := 1 if f["name"] == "frame.bmp" else int(f["name"][6:-4])) in captures]
    colors = {}
    for frame, t in shown:
        for j, label in enumerate("RGB"):
            if all(rgb[j] >= 205 and max(rgb[(j+1)%3], rgb[(j+2)%3]) < 80 for rgb in frame["pixels"]):
                colors.setdefault(label, t)
    return dict(speaker=speaker, cycles=len(cycles), complete=complete, jumps=jumps, active_jumps=missing,
                threshold_ppm=10000, active_seconds=seconds, segments=segments, captured_color_us=colors,
                capture_match=len(shown) == len(captures) and list(colors) == list("RGB"),
                max_cycle_frames=max((c["frames"] for c in cycles), default=0),
                tail_nonzero=sum(c["nonzero"] for c in cycles if c["peak_ppm"] < 10000))


def verify(args):
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    native = args.mode == "native"
    extra_hold = getattr(args, "extra_hold", 0)
    if extra_hold and (not native or not 1 <= extra_hold <= 10):
        raise ValueError("extra hold requires native playback and 1 to 10 additional seconds")
    hardware = getattr(args, "default_adapter", False)
    trace_adapter = hardware or getattr(args, "trace_adapter", False)
    every_frame = getattr(args, "every_frame", False)
    # The taps wait for a still picture, which an interval would miss when it follows the previous frame too soon.
    each = every_frame or args.mode == "controls"
    if every_frame and (args.mode != "web" or getattr(args, "audio", False)):
        raise ValueError("full frame geometry check requires silent inline web playback")
    common = "-framework UIKit -framework QuartzCore -framework Metal -framework Foundation -fobjc-arc".split()
    if native:
        app = build_system_sample("NativeVideoClip", "video_player.m", "-DVIDEO_CLIP_PROBE",
                                  *([f"-DVIDEO_EXTRA_HOLD_SECONDS={extra_hold}"] if extra_hold else []), *common,
                                  *"-framework AVFoundation -framework CoreVideo -framework CoreMedia -lobjc".split(),
                                  output_dir=out / "probes")
    else:
        app = build_system_sample("NativeWebVideo", "web_view.m", "-DWEB_SESSION_PROBE", "-DWEB_VIDEO_PROBE",
                                  *common, *"-framework CoreGraphics -framework WebKit -framework IOSurface".split(),
                                  output_dir=out / "probes")
    info = plistlib.loads((app / "Info.plist").read_bytes())
    calls = []
    audio = getattr(args, "audio", False)
    clip = movie(audio=audio, reordered=getattr(args, "reordered", False))
    media = "/clip.mov" if audio else "/clip.mp4"
    folder = out / "playback"
    controls = args.mode == "controls"
    page = PAGE.replace(b"</script>", CONTROLS + b"</script>") if controls else PAGE
    if audio:
        page = page.replace(b"playsinline muted", b"playsinline").replace(b"/clip.mp4", media.encode())
    with ThreadingHTTPServer(("127.0.0.1", 0), handler(clip, calls, page)) as server:
        info["TestPort"] = server.server_port
        (app / "Info.plist").write_bytes(plistlib.dumps(info))
        thread = threading.Thread(target=server.serve_forever)
        thread.start()
        try:
            if native:
                folder.mkdir()
                settings = folder / "display.json"
                settings.write_text(json.dumps({"profile": args.profile, "orientation": "portrait"}))
                cmd = [args.runner.resolve(), args.scene_host.resolve(), "--client-app", app, "--dyld-cache",
                       args.cache.resolve(), "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                       "--shim", args.shim.resolve(), "--hidden-window", "--mute-audio", "--device-state", out / "device",
                       "--network", "--report", folder / "run.json", "--exec-timeout-ms", "40000",
                       "--display-settings", settings, "--capture-frame", folder / "frame.bmp",
                       "--capture-frame-count", "35", "--capture-frame-interval-ms", "300",
                       "--diag-env", f"VIDEO_PATH=http://127.0.0.1:{server.server_port}{media}",
                       *(["--diag-env", "VIDEO_AUDIO=1", "--frame-timings", folder / "timing.csv"] if audio else []),
                       "--diag-env", "VIDEO_MODE=layer", "--", info["CFBundleIdentifier"]]
            else:
                cmd = [sys.executable, ROOT / "scripts/dev/tap_drive.py", app, info["CFBundleIdentifier"],
                       out / "device", folder, "55", "95,410,0,64,192;267,548,0,64,192",
                       *(["80,65,224,128,32;290,65,224,128,32"] if controls else []),
                       "--scene-host", args.scene_host.resolve(), "--runner", args.runner.resolve(),
                       "--cache", args.cache.resolve(), "--host-cache", out / "host-cache", "--profile", args.profile,
                       "--shim", args.shim.resolve(), "--interval-ms", "0" if each else "200", "--frames", "900" if each else "45",
                       "--frame-timings", "--trace-slots"]
                if hardware:
                    cmd.append("--default-adapter")
            with (out / "driver.log").open("wb") as log:
                env = dict(os.environ, IPA_D3D12_WARP="1")
                if hardware:
                    env.pop("IPA_D3D12_WARP", None)
                if trace_adapter:
                    env["IPA_METAL_LOCK_TIMING"] = "1"
                if audio:
                    env["IPA_TRACE_AUDIO_CYCLES"] = "1"
                run = subprocess.run(cmd, stdout=log, stderr=subprocess.STDOUT, timeout=100, cwd=ROOT,
                                     env=env, creationflags=subprocess.CREATE_NO_WINDOW)
        finally:
            server.shutdown()
            thread.join()
            (out / "requests.json").write_text(json.dumps(calls, indent=2), encoding="utf8")
    report = json.loads((folder / "run.json").read_bytes())
    client = report["client"]
    frames, colors = inspect_frames(folder, args.profile)
    output = client["stdout"]
    ranges = [r["bounds"] for r in calls if r["code"] == 206 and r["path"] == media]
    checks = dict(exit=not run.returncode and not client["exit_code"] and not client["fault"],
                  ranges=(0, 1) in ranges and (0, len(clip)-1) in ranges, colors=colors == "RGB")
    if every_frame:
        checks["extent"], failures = check_video_extent(
            frames, (folder / "timing.csv").read_text(encoding="ascii"), client["presented_frames"])
        if failures:
            print("Video geometry:", failures, flush=True)
    if native:
        times = [float(t) for t in re.findall(r"presentation 64x64 time ([0-9.]+) rate [01]\.0", output)]
        checks.update(item="item status 1 error none 0" in output, time=len(times) == 1 and 5.95 <= times[0] <= 6)
        if extra_hold:
            checks["extra_hold"] = f"extra hold {extra_hold} seconds" in output
    else:
        events = json.loads((folder / "events.json").read_bytes())["events"]
        times = [float(t) for t in re.findall(r"page state: timeupdate ([0-9.]+)", output)]
        checks.update(click=len(events) == (2 if controls else 1) and "page state: clicked" in output,
                      # The clock of the page runs on until WebKit has handled the end of the movie, and is set back to 6 s then.
                      time=len(times) > 1 and max(times) <= 6.1 and times[-1] > 4 and
                      (shown := [min(t, 6.0) for t in times]) == sorted(shown),
                      end=bool(re.search(r"page state: ended 6\.000 \d 64x64", output)))
        if controls:
            log = (folder / "run.log").read_text(encoding="utf8", errors="replace")
            retired = re.search(r"\[render-slot\] import .*?slot=(\d+) .*?\[render-slot\] retire .*?slot=\1 live=0", log, re.S)
            checks.update(hold="page state: held " in output and "page state: resumed " in output,
                          removed="page state: removed " in output and bool(frames) and all(
                              max(abs(x-y) for x, y in zip(rgb, (128,64,128,255))) <= 4 for rgb in frames[-1]["pixels"]),
                          retired=bool(retired))
    sound = None
    if audio:
        speaker = next((d for d in report.get("audio_devices", []) if d["uid"] == "Speaker"), {})
        cycle_log = out / "driver.log" if native else folder / "run.log"
        sound = sound_stats(cycle_log.read_text(encoding="utf8", errors="replace"), speaker,
                            (folder / "timing.csv").read_text(encoding="ascii"), frames)
        segments = sound["segments"]
        checks.update(muted=client.get("audio_muted") is True,
                      tone=len(segments) == (2 if controls else 1) and all(430 <= s["hz"] <= 450 for s in segments)
                      and 5.7 <= sound["active_seconds"] <= 6.2,
                      continuous=sound["complete"] and not sound["active_jumps"] and sound["capture_match"],
                      level=10000 <= speaker.get("peak_millionths", 0) <= 1000000,
                      delivery=speaker.get("host_submitted_frames", 0) >= 5.7*48000 and
                      speaker.get("host_played_frames", 0) >= 5.7*48000 and
                      speaker.get("host_dropped_frames") == 0 and speaker.get("host_empty_queue_refills") == 0)
        if controls:
            checks["silent_on_hold"] = (len(segments) == 2 and len(events) == 2 and
                                        segments[0]["end_us"] < events[1]["pressed_qpc_us"] < segments[1]["start_us"])
        print(sound, flush=True)
    render = {"requested": "DXGI default" if hardware else "WARP"}
    if trace_adapter:
        source = out / "driver.log" if native else folder / "run.log"
        render["observed"] = observed_adapters(source)
        checks["adapter_observed"] = bool(render["observed"])
    shutdown = service_shutdown(report)
    clean = shutdown is not None and not any(
        job["deadline_kill"] or job["unscheduled"] or job["fault"] for job in shutdown["jobs"])
    if getattr(args, "strict_shutdown", False):
        checks["service_shutdown"] = clean
    (out / "result.json").write_text(json.dumps(dict(sha256=hashlib.sha256(clip).hexdigest(), checks=checks, sound=sound, render=render,
                                                    extra_hold_seconds=extra_hold, service_shutdown=shutdown,
                                                    shutdown_ok=clean if shutdown is not None else None,
                                                    frames=frames, colors=colors, times=times), indent=2),
                                    encoding="utf8")
    print(checks, colors, flush=True)
    if not all(checks.values()):
        raise RuntimeError(f"{args.mode} video playback: see {out}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mode", choices=["web", "native", "controls"], default="web")
    parser.add_argument("--every-frame", action="store_true", help="check the silent web video's geometry on every present")
    parser.add_argument("--reordered", action="store_true", help="play a movie whose pictures are decoded in another order than shown")
    parser.add_argument("--default-adapter", action="store_true", help="use DXGI's default adapter and record the observed Metal device")
    parser.add_argument("--trace-adapter", action="store_true", help="record the observed Metal device also for WARP")
    parser.add_argument("--strict-shutdown", action="store_true", help="also require a complete service report without deadline kills, unscheduled signals or faults")
    parser.add_argument("--extra-hold", type=int, default=0, help="native diagnostic only: extra seconds before app exit, separate from service shutdown")
    parser.add_argument("--audio", action="store_true", help="add a 440 Hz PCM track, inspect Speaker with host muted")
    parser.add_argument("--profile", choices=["iphone13", "iphone_max", "iphone_se", "ipad"], default="iphone13")
    parser.add_argument("--cache", type=Path, default=ROOT / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e")
    for key in ("runner", "shim", "scene-host", "out"):
        parser.add_argument("--" + key, type=Path, required=True)
    args = parser.parse_args()
    if args.audio and args.profile != "iphone_max":
        parser.error("--audio requires --profile iphone_max and the matching DeviceTree.d84ap next to the runner")
    verify(args)
