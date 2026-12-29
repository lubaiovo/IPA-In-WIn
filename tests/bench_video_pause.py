"""Build with --build --ffmpeg PATH. Run with --runner PATH --cache PATH --shim A [--shim B] --runs 4."""
import argparse
import csv
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / ".build/video-pause"
APP = OUT / "VideoPause.app"
SCENE = OUT / "SceneHost.app"
NAMES = ("metal", "player", "sample", "list")


def build(ffmpeg):
    sys.path.insert(0, str(ROOT / "scripts"))
    from build_native_dyld_sample import build_system_sample
    from build_scene_host import build as scene
    scene(SCENE)
    build_system_sample("VideoPause", "video_pause.m", "-fobjc-arc", "-lobjc", *(
        flag for lib in ("UIKit", "QuartzCore", "Metal", "AVFoundation", "CoreMedia", "Foundation", "CoreGraphics")
        for flag in ("-framework", lib)), output_dir=OUT)
    for fps in (30, 60):
        # Each frame has 10 data bits and white/black reference bars.
        raw = b"".join(b"".join(bytes([255 if (n | 1024) & (1 << i) else 0])*20
                                for i in range(12))*56 for n in range(fps*9))
        subprocess.run([ffmpeg, "-loglevel", "error", "-y", "-f", "rawvideo", "-pix_fmt", "gray",
                        "-s", "240x56", "-r", str(fps), "-i", "-", "-filter_threads", "1", "-c:v", "libx264",
                        "-threads", "2", "-bf", "0", "-g", str(fps), "-pix_fmt", "yuv420p", APP/f"bars{fps}.mp4"],
                       input=raw, check=True)


def read_frame(path):
    with path.open("rb") as f:
        header = f.read(54)
        offset, w, h = struct.unpack_from("<I4xii", header, 10)
        if header[:2] != b"BM" or w < 240 or w % 240 or h != -360*(w//240):
            raise ValueError((path, w, h))
        scale = w//240
        for y in (60, 116, 172, 212):
            f.seek(offset + y*scale*w*4)
            row = f.read(w*4)
            bars = [row[(10+i*20)*scale*4+1] for i in range(12)]
            if bars[10] < 180 or bars[11] > 75:
                yield None
            else:
                yield sum(1 << i for i, v in enumerate(bars[:10]) if v >= 128)


def stats(rows, index, fps):
    frames = [(t, bars[index]) for t, bars in rows]
    if any(n is None for _, n in frames):
        raise ValueError(f"missing barcode in {NAMES[index]}")
    changes = [item for j, item in enumerate(frames) if not j or frames[j-1][1] != item[1]]
    pairs = list(zip(changes, changes[1:]))
    gaps = [(b-a)/1000 for (a, _), (b, _) in pairs]
    gaps.append((frames[-1][0]-changes[-1][0])/1000)
    return dict(seen=len(changes), lost=sum(max(0, j-i-1) for (_, i), (_, j) in pairs),
                backward=sum(j < i for (_, i), (_, j) in pairs), stalls=sum(d > 1500/fps for d in gaps),
                longest=round(max(gaps, default=0), 2))


def analyze(rows, fps):
    # Split by the step encoded in the displayed list. Do not count jumps
    # across phase boundaries. Keep the raw sequences for checking stalls.
    result = {}
    for second in range(2, 8):
        phase = [(t, bars) for t, bars in rows if bars[-1] is not None and bars[-1]//60 == second]
        if len(phase) < 5:
            raise ValueError(f"missing phase {second}")
        result[second] = {name: stats(phase, i, 60 if name == "list" else fps) for i, name in enumerate(NAMES)}
        # The list encodes the display link's absolute 60 Hz step. Unlike
        # movie PTS, the first and last expected numbers are known here.
        result[second]["list"]["lost"] = 60 - len({bars[-1] for _, bars in phase})
    return result


def run(args, shim, fps, directory):
    directory.mkdir(parents=True)
    display = directory/"display.json"
    display.write_text(json.dumps(dict(profile="custom", width=240, height=360, refresh_hz=60)))
    with tempfile.TemporaryDirectory(dir=OUT, ignore_cleanup_errors=True) as tmp:
        d = Path(tmp)
        command = [args.runner, SCENE, "--client-app", APP, "--dyld-cache", args.cache, "--dyld-start",
                   "--launchd-service", "com.apple.frontboard.systemappservices", "--device-state", d/"device",
                   "--host-cache", OUT/"cache", "--shim", shim, "--hidden-window", "--mute-audio",
                   "--display-settings", display, "--frame-timings", directory/"frames.csv",
                   "--capture-frame", d/"f.bmp", "--capture-frame-count", "800",
                   "--diag-env", f"PAUSE_FPS={fps}", "--diag-env", f"PAUSE_MS={args.busy}",
                   "--diag-env", "IPA_TRACE_GPU_WINDOWS=1", "--diag-env", "IPA_TRACE_RENDER_SLOTS=1",
                   "--exec-timeout-ms", "60000", "--", "dev.ipaworkbench.native.videopause"]
        with (directory/"log").open("wb") as log:
            subprocess.run(command, stdout=log, stderr=subprocess.STDOUT, check=True, timeout=75)
        rows = []
        with (directory/"frames.csv").open() as f:
            for row in csv.DictReader(f):
                n = int(row["frame"])
                path = d/("f.bmp" if n == 1 else f"f-{n}.bmp")
                rows.append((int(row["dxgi_present_us"]), list(read_frame(path))))
        (directory/"bars.json").write_text(json.dumps(rows))
        summary = analyze(rows, fps)
        (directory/"stats.json").write_text(json.dumps(summary, indent=2))
        for phase in (0, 1):
            print(directory.name, "busy" if phase else "idle", {
                name: sum(values[name]["lost"] for s, values in summary.items() if s%2 == phase)
                for name in NAMES}, flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", action="store_true")
    parser.add_argument("--ffmpeg", default="ffmpeg")
    parser.add_argument("--runner", type=Path)
    parser.add_argument("--cache", type=Path)
    parser.add_argument("--shim", type=Path, action="append")
    parser.add_argument("--busy", type=int, choices=range(20, 61), metavar="20..60", default=40)
    parser.add_argument("--fps", type=int, choices=(30, 60), nargs="+", default=[30, 60])
    parser.add_argument("--pause-file", type=Path)
    parser.add_argument("--runs", type=int, default=1)
    parser.add_argument("--out", type=Path, default=OUT/"results")
    args = parser.parse_args()
    OUT.mkdir(parents=True, exist_ok=True)
    if args.build:
        build(args.ffmpeg)
        return
    if not args.runner or not args.cache or not args.shim:
        parser.error("specify --runner, --cache and --shim")
    for i in range(args.runs):
        for fps in args.fps:
            for shim in args.shim:
                if args.pause_file and args.pause_file.exists():
                    raise SystemExit("timing in progress")
                run(args, shim, fps, args.out/f"{i}-{fps}-{shim.stem}")


if __name__ == "__main__":
    main()
