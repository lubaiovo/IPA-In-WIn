"""Compare guest process launches and the idle app's loaded images."""
import argparse
from collections import Counter
import os
from pathlib import Path
import re
import tempfile
from verify_camera import WORK, build_app, frameworks, launch

parser = argparse.ArgumentParser()
parser.add_argument("--build-only", action="store_true")
for option in ("runner", "scene-host", "shim", "runtime"):
    parser.add_argument("--" + option, type=Path)
parser.add_argument("--profile", default="iphone13")
args = parser.parse_args()
app = WORK / "CameraIdle.app"
WORK.mkdir(parents=True, exist_ok=True)
os.environ.update(IPA_D3D12_WARP="1", MSYS2_ARG_CONV_EXCL="*")
if args.build_only:
    build_app(app, "camera_idle.m", *frameworks("Foundation", "UIKit"))
    raise SystemExit(0)

results = []
for enabled in (False, True):
    with tempfile.TemporaryDirectory(dir=WORK, ignore_cleanup_errors=True) as folder:
        label = f"{args.runner.stem}-{args.profile}-idle-{int(enabled)}"
        code, out, log = launch(args, Path(folder), app, label, *(["--camera-pattern"] if enabled else []))
        if code or "camera done" not in out or "[alert]" in out:
            raise SystemExit(f"unexpected idle result, see {log}")
        lines = out.splitlines()
        jobs = Counter(s[7:].split(" mh=")[0] for s in lines if s.startswith("[exec] "))
        images = Counter(s[6:] for s in lines if s.startswith("image "))
        actual = re.search(r"camera idle images=(\d+)", out)
        if not actual or not int(actual[1]) or not jobs or any(job.endswith("/mediaserverd") for job in jobs):
            raise SystemExit(f"unexpected idle process or missing observations, see {log}")
        print(label, sum(jobs.values()), int(actual[1]))
        # Guest stdout can interleave with other processes' diagnostics.
        if int(actual[1]) != sum(images.values()) or any("[" in path for path in images):
            print("incomplete image list, using the dyld count only")
            images = None
        results.append((jobs, images))
for name, off, on in zip(("jobs", "images"), *results):
    if off is not None and on is not None:
        print(name, "added", on-off, "removed", off-on)
