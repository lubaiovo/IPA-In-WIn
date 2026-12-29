"""Check the first two presentations after hidden input with the interval budget spent."""
import csv
import json
from pathlib import Path
import plistlib
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts/dev"))
from analyze_frame_content import analyze


def verify(runner, scene, app, cache, shim, out, *, landscape=False, gpu=False, count=2):
    bundle = plistlib.loads((app / "Info.plist").read_bytes())["CFBundleIdentifier"]
    with tempfile.TemporaryDirectory(dir=out) as temp:
        folder = Path(temp) / "run"
        command = [sys.executable, ROOT / "scripts/dev/tap_drive.py", app, bundle,
                   Path(temp) / "device", folder, "35", "45,100,255,0,0/60,126,1100",
                   "--offline", "--runner", runner, "--shim", shim, "--scene-host", scene,
                   "--cache", cache, "--host-cache", Path(temp) / "host-cache", "--frame-hashes", "--frames", "1", "--interval-ms", "60000",
                   "--capture-after-press", str(count)]
        if landscape:
            command.append("--landscape")
        if gpu:
            command.append("--default-adapter")
        result = subprocess.run(command, capture_output=True, timeout=80, cwd=ROOT,
                                creationflags=subprocess.CREATE_NO_WINDOW)
        name = f"press-{int(landscape)}-{int(gpu)}-{count}"
        log = out / (name + ".log")
        log.write_bytes(result.stdout + result.stderr +
                        ((folder / "run.log").read_bytes() if (folder / "run.log").exists() else b""))
        if result.returncode:
            raise RuntimeError(f"hidden drag failed, see {log}")
        data = analyze(folder)
        events = json.loads((folder / "events.json").read_bytes())
        with (folder / "timing.csv").open() as f:
            rows = list(csv.DictReader(f))
        width, height = (2532, 1170) if landscape else (1170, 2532)
        expected = ["0000ffff", "ff0000ff", "ff00ffff", "00ff00ff"]
        colors = []
        for index in data["checked_bitmaps"]:
            path = folder / ("frame" + ("" if index == 1 else f"-{index}") + ".bmp")
            image = path.read_bytes()
            offset = int.from_bytes(image[10:14], "little") + (100*3*width + 45*3)*4
            colors.append(image[offset:offset+4].hex())
        captured = [i+1 for i,r in enumerate(rows) if r["captured"] == "1"]
        summary = dict(data, captured=captured, colors=colors, events=events)
        (out / (name + ".json")).write_text(json.dumps(summary, indent=2), encoding="utf8")
        if (data["fault"] or data["exit"] or len(rows) != 4 or len(events["events"]) != 1
                or not int(rows[0]["dxgi_present_us"]) < events["events"][0]["pressed_qpc_us"] < int(rows[1]["dxgi_present_us"])
                or any((int(r["width"]), int(r["height"])) != (width, height) for r in rows)
                or captured != list(range(1, min(4, 1+count)+1))
                or data["checked_bitmaps"] != sorted(set(captured + [4]))
                or colors != [expected[i-1] for i in data["checked_bitmaps"]]):
            raise RuntimeError(f"incorrect press captures, see {out / (name+'.json')}")
        return dict(captured=captured, colors=colors)
