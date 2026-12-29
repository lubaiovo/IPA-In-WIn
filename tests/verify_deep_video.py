"""Ten bit HEVC in an AVPlayerLayer: BT.709, HLG and PQ (fixture_hevc10.py).

The software decoder of iOS makes 'x420' surfaces of them. The compositor has
to draw those on the GPU: with one it did not take, the whole window went back
to the CPU, 80 to 140 ms a frame. Checks the three colors, in order, and that
no window left the GPU.
"""
from pathlib import Path
import re
import struct
import tempfile
import threading
from http.server import ThreadingHTTPServer

from build_native_dyld_sample import build_system_sample
from fixture_hevc10 import CLIPS
from verify_web_video import handler


def middle(path):
    """RGB in the middle of a frame, where the video is."""
    data = path.read_bytes()
    width, height = struct.unpack_from("<ii", data, 18)
    at = 54 + (abs(height) // 2 * width + width // 2) * 4
    return data[at + 2], data[at + 1], data[at]


def dominant(color):
    top = max(color)
    return color.index(top) if top > 60 and sorted(color)[1] < top * 0.75 else None


def run_deep_videos(execute, scene_host, cache, shim):
    app = build_system_sample("NativeVideoClip", "video_player.m", "-DVIDEO_CLIP_PROBE", "-lobjc", "-fobjc-arc", *(
        x for f in ("UIKit", "QuartzCore", "Metal", "AVFoundation", "CoreVideo", "CoreMedia", "Foundation")
        for x in ("-framework", f)))
    for name, clip in CLIPS.items():
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory, \
                ThreadingHTTPServer(("127.0.0.1", 0), handler(clip, [])) as server:
            threading.Thread(target=server.serve_forever, daemon=True).start()
            try:
                result = execute("video-ten-bit-" + name, scene_host, "--client-app", app, "--dyld-cache", cache,
                                 "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                                 "--device-state", Path(directory) / "device", "--shim", shim, "--hidden-window",
                                 "--network", "--mute-audio", "--capture-frame", Path(directory) / "frame.bmp",
                                 "--capture-frame-count", "60", "--capture-frame-interval-ms", "150",
                                 "--diag-env", f"VIDEO_PATH=http://127.0.0.1:{server.server_port}/clip.mp4",
                                 "--diag-env", "VIDEO_MODE=layer", "--diag-env", "IPA_TRACE_GPU_WINDOWS=1",
                                 "--exec-timeout-ms", "60000", "--", "dev.ipaworkbench.native.nativevideoclip")
            finally:
                server.shutdown()
            frames = sorted(Path(directory).glob("frame-*.bmp"), key=lambda p: int(p.stem.split("-")[1]))
            colors = [middle(p) for p in frames]
        seen = [d for d in map(dominant, colors) if d is not None]
        order = [d for i, d in enumerate(seen) if not i or d != seen[i - 1]]
        left = result.stderr.count("not composed: a slot without a surface")
        played = re.search(r"presentation 128x128 time ([0-9.]+)", result.stdout)
        yield name, (result.returncode == 0 and "item status 1 error none 0" in result.stdout and played is not None and
                     order == [0, 1, 2] and left == 0), (order, left, colors[::6], result.stdout[-300:], result.stderr[-500:])
