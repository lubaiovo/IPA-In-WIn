"""The share sheet of an App: it opens, copies, performs an activity of the App itself, and is cancelled in two ways."""
import json
import re
import subprocess
import sys
import tempfile
import time
from pathlib import Path

from verify_window_keyboard import Window

TEXT, PICTURE = (195, 200), (195, 700)  # what a tap on the sample shares
COPY, OWN, CLOSE = (195, 612), (195, 673), (361, 412)  # on the sheet of the text
# Each round: what is shared, where the sheet is tapped, and how the App hears of it.
ROUNDS = [(TEXT, COPY, r"^share completed 1 type com\.apple\.UIKit\.activity\.CopyToPasteboard error none$"),
          (TEXT, OWN, r"^share completed 1 type OwnActivity error none$"),
          (TEXT, CLOSE, r"^share completed 0 type none error none$"),
          (PICTURE, TEXT, r"^share completed 0 type none error none$")]  # beside the sheet


def verify(runner, scene, app, cache, shim, log, *, seconds=90, extra=()):
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp:
        settings = Path(tmp) / "display.json"
        settings.write_text(json.dumps({"profile": "iphone13", "orientation": "portrait", "languages": ["en"], "region": "US"}), encoding="utf8")
        with Path(log).open("wb") as file:
            process = subprocess.Popen([str(v) for v in (
                runner, scene, "--client-app", app, "--dyld-cache", cache, "--dyld-start", "--launchd-service",
                "com.apple.frontboard.systemappservices", "--shim", shim, "--hidden-window", "--mute-audio", "--device-state", Path(tmp) / "device",
                "--display-settings", settings, *extra, "--exec-timeout-ms", seconds * 1000,
                "--", "dev.ipaworkbench.native.nativesharesheet")], stdout=file, stderr=subprocess.STDOUT, creationflags=0x08000000)
        try:
            w = Window(process, log, time.monotonic() + seconds)
            w.wait(r"^share sample ready$")
            time.sleep(1)
            for shared, tapped, heard in ROUNDS:
                w.click(*shared)
                w.wait(r"^share sheet presented 1 at 0,\d{3} 390x\d{3}$")  # the lower half: drawn by the App itself
                time.sleep(2)
                w.click(*tapped)
                w.wait(heard)
                time.sleep(1.5)
            w.post(w.frame, 0x10, 0, 0)
            process.wait(15)
        finally:
            process.kill()
            process.wait()
        text = w.text()
    result = {"exit": process.returncode, "pasteboard": re.findall(r"^pasteboard changed .+", text, re.M),
              "own": re.findall(r"^own activity .+", text, re.M), "missing": re.findall(r"unimplemented: share sheet.+", text)}
    assert result == {"exit": 0, "pasteboard": ["pasteboard changed 1 text Hello from the App url none images 0"],
                      "own": ["own activity OwnActivity got 2 items"], "missing": []}, result
    return result


def build(output_dir=None):
    root = Path(__file__).resolve().parents[1]
    sys.path[:0] = [str(root / "scripts")]
    from build_native_dyld_sample import build_system_sample, entitle
    return entitle(build_system_sample("NativeShareSheet", "share_sheet.m", *"-framework UIKit -framework Foundation -framework CoreGraphics -lobjc -fobjc-arc".split(),
                                       **({"output_dir": output_dir} if output_dir else {})), "dev.ipaworkbench.native.nativesharesheet")


if __name__ == "__main__":
    import argparse
    root = Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", type=Path, required=True)
    parser.add_argument("--shim", type=Path, required=True)
    parser.add_argument("--scene", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True, help="a new folder")
    args = parser.parse_args()
    args.out.mkdir(parents=True)
    print(json.dumps(verify(args.runner, args.scene, build(args.out.resolve()), root / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e",
                            args.shim, args.out / "run.log"), ensure_ascii=False, indent=1))
