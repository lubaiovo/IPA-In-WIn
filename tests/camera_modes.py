"""Run independent capture probes with generated sources only."""
import argparse
import os
from pathlib import Path
import tempfile
import time
from verify_camera import WORK, frameworks, build_app, launch

CASES = {"survey": 0, "movie": 1, "sound": 2, "hd": 3, "jpeg": 4, "heic": 5, "pixels": 6,
         "picker": 7, "document": 8, "cancel": 9}


def touch(process, log, name):
    import ctypes
    from ctypes import wintypes
    from verify_text_input import find_picture
    while b"controls end" not in log.read_bytes():
        if process.poll() is not None:
            return
        time.sleep(0.1)
    user, picture = find_picture(process.pid, time.monotonic()+2)
    window = wintypes.HWND(picture)
    area = wintypes.RECT()
    user.GetClientRect(window, ctypes.byref(area))
    # The wide view has the entire sensor pattern. VisionKit's Photo
    # filter retains the original colors without document enhancement.
    targets = {"picker": ("CAMZoomButton", "CUShutterButton", "Use Photo"),
               "cancel": ("CAMFlipButton", "Cancel"), "document": (
                   "Auto", "Show filter settings", "Photo", "Take picture", "Keep Scan", "Save")}[name]
    for target in targets:
        while process.poll() is None:
            text = log.read_text(encoding="utf8", errors="replace")
            current = text.rsplit("controls end", 1)[0].rsplit("controls begin", 1)[-1]
            lines = [line.split(maxsplit=4) for line in current.splitlines() if line.startswith("control ")]
            if target == "Take picture" and not any("Manual" in row for row in lines):
                time.sleep(0.1)
                continue
            # On a tablet the two choices are separate, on a phone the
            # current mode is the title of a toggle.
            if target == "Auto" and any("Manual" in row for row in lines):
                target = "Manual"
            match = next((row for row in lines if target in row[3:] or
                          (target == "Save" and (row[3] == "ICDocCamSaveButton" or
                                                 len(row) > 4 and row[4].startswith("Save")))), None)
            if match:
                break
            time.sleep(0.1)
        else:
            return
        time.sleep(0.55 if target in ("Manual", "Auto", "Keep Scan", "CUShutterButton", "Show filter settings") else 0.25)
        if process.poll() is not None:
            return
        print("touch", target, flush=True)
        at = round(float(match[2])*area.bottom) << 16 | round(float(match[1])*area.right)
        for message, buttons in ((0x201, 1), (0x202, 0)):
            user.PostMessageW(window, message, buttons, at)
            time.sleep(0.1)
        if target == "CAMFlipButton":
            time.sleep(1.4)
        if target == "CAMZoomButton":
            # The shutter can be disabled and re-enabled during the zoom.
            # Poll a fresh control snapshot after the transition.
            time.sleep(0.9)


def passed(name, code, out):
    if name == "heic" and code == 17 and "camera unavailable hvc1" in out:
        print("HEIC unavailable on this system, no encode attempted")
        return True
    if code or "camera done" not in out:
        return False
    if name == "survey":
        return (out.count("camera preset AVCaptureSessionPresetPhoto=1") == 2
                and out.count("camera set Photo -> AVCaptureSessionPresetPhoto") == 2
                and "camera pass=1 position=2" in out and "camera pass=2 position=1" in out
                and all("camera frame=" + fmt in out for fmt in ("34323076", "34323066", "42475241")))
    if name == "hd":
        return [line.split()[2] for line in out.splitlines() if line.startswith("camera frame=")] == [
            "640x480", "1280x720", "640x480"]
    if name == "pixels":
        return out.count("matches=72/72") == 8
    if name in ("jpeg", "heic"):
        return "camera resolved=1280x720" in out and "bars=1" in out
    if name == "picker":
        return "camera image 1280x720" in out and "bars=1" in out
    if name == "cancel":
        return all(s in out for s in ("camera picker cancelled", "camera picker device=0", "camera picker device=1"))
    if name == "document":
        return "camera document pages=1" in out
    if name in ("movie", "sound"):
        return ("camera video duration=" in out and "camera vide tracks=1" in out and
                ("camera tone rate=" in out if name == "sound" else "camera soun tracks=0" in out))
    return False


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--build-only", action="store_true")
    for item in ("runner", "scene-host", "shim", "runtime"):
        parser.add_argument("--" + item, type=Path)
    parser.add_argument("--profile", default="iphone13")
    parser.add_argument("cases", nargs="*")
    args = parser.parse_args()
    os.environ.update(IPA_D3D12_WARP="1", MSYS2_ARG_CONV_EXCL="*")
    WORK.mkdir(parents=True, exist_ok=True)
    failed = False
    for name in args.cases or CASES:
        app = WORK / f"Camera{name.title()}.app"
        if args.build_only:
            if name in ("picker", "document", "cancel"):
                build_app(app, "camera_ui.m", f"-DCASE={CASES[name]}",
                          *frameworks("Foundation", "UIKit", "AVFoundation", "VisionKit", "CoreGraphics"))
                continue
            if name in ("jpeg", "heic"):
                build_app(app, "camera_outputs.m", f"-DIPA_CAMERA_HEIC={int(name == 'heic')}",
                          "-DIPA_CAMERA_PHOTO_TEST", "-DIPA_CAMERA_MAX",
                          *frameworks("Foundation", "UIKit", "AVFoundation", "CoreMedia", "QuartzCore", "ImageIO", "CoreGraphics"))
                continue
            build_app(app, "camera_modes.m", f"-DCASE={CASES[name]}",
                      *frameworks("Foundation", "UIKit", "AVFoundation", "CoreMedia", "CoreVideo"),
                      microphone=name == "sound")
            continue
        with tempfile.TemporaryDirectory(dir=WORK, ignore_cleanup_errors=True) as folder:
            label = f"{args.runner.stem}-{args.profile}-{name}"
            code, out, log = launch(args, Path(folder), app, label, "--camera-pattern", "--alert-answers", "00",
                                    *(["--microphone-tone"] if name == "sound" else []),
                                    interact=(lambda p, log: touch(p, log, name)) if name in ("document", "picker", "cancel") else None)
            ok = passed(name, code, out)
            print(f"{label} exit={code} {'PASS' if ok else 'FAIL'} log={log}", flush=True)
            failed |= not ok
    return int(failed)


if __name__ == "__main__":
    raise SystemExit(main())
