"""Camera discovery and a separate Vision check of one host frame. No hardware access.

Build under the project build lock in an x64 developer shell. Run with a
runner and the corresponding paired SceneHost, shim and iPhone system files.
"""
import argparse
import json
import os
from pathlib import Path
import plistlib
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
WORK = ROOT / ".build/camera-test"
APP = WORK / "NativeCamera.app"
PATTERN = WORK / "camera_pattern.exe"
IDLE = subprocess.CREATE_NO_WINDOW | subprocess.IDLE_PRIORITY_CLASS
# samples/native/camera_outputs.m: an App with a preview, one that also reads codes, one that also takes a picture.
OUTPUTS = {"NativeCameraPreview": None, "NativeCameraCodes": "IPA_CAMERA_METADATA_TEST", "NativeCameraStills": "IPA_CAMERA_PHOTO_TEST"}


def frameworks(*names):
    return [arg for name in names for arg in ("-framework", name)]


def build_app(app, source, *flags, microphone=False):
    sys.path.insert(0, str(ROOT / "scripts"))
    from build_native_dyld_sample import build_system_sample
    from build_native_samples import THEOS
    build_system_sample(app.stem, source, "-O2", "-fblocks", "-fobjc-arc", *flags, output_dir=WORK)
    info = app / "Info.plist"
    values = dict(plistlib.loads(info.read_bytes()), NSCameraUsageDescription="Camera discovery",
                  UIDeviceFamily=[1, 2], UILaunchScreen={})
    if microphone:
        values["NSMicrophoneUsageDescription"] = "Record a test tone"
    info.write_bytes(plistlib.dumps(values))
    # The foreground monitor matches the signing identifier to the actual scene.
    bid = plistlib.loads(info.read_bytes())["CFBundleIdentifier"]
    entitlements = WORK / "camera-entitlements.plist"
    entitlements.write_bytes(plistlib.dumps({"application-identifier": "TESTLOCAL1." + bid,
                                            "com.apple.developer.team-identifier": "TESTLOCAL1"}))
    subprocess.run([THEOS / "bin/ldid.exe", "-Hsha256", "-I" + bid, "-S" + str(entitlements), app.stem], cwd=app, check=True,
                   creationflags=IDLE)


def build(video, interruption):
    flags = frameworks("Foundation", "UIKit", "AVFoundation", "Vision", "CoreVideo", "CoreMedia")
    if video:
        flags.append("-DIPA_CAMERA_VIDEO_TEST")
    if interruption:
        flags.append("-DIPA_CAMERA_INTERRUPTION_TEST")
    build_app(APP, "camera_probe.m", *flags)
    if video:
        for name, define in OUTPUTS.items():
            build_app(WORK / f"{name}.app", "camera_outputs.m", *(["-D" + define] if define else []),
                      *frameworks("Foundation", "UIKit", "AVFoundation", "CoreMedia", "QuartzCore", "ImageIO", "CoreGraphics"))
        return
    subprocess.run(["cl", "/nologo", "/std:c++20", "/EHsc", "/O2", "/I", ROOT / "native/src",
                    ROOT / "tests/camera_pattern.cpp", ROOT / "native/src/camera_frame.cpp",
                    "/Fe:" + str(PATTERN)], cwd=WORK, check=True)


def wait_for_runner():
    # A directory that exists while a full regression has the machine; unset, nothing to wait for.
    lock = os.environ.get("IPA_QUIET_LOCK")
    while lock and Path(lock).exists():
        time.sleep(30)


def run_modes(args):
    """Build or run the required generated-source checks for this display."""
    options = ["--runtime", args.runtime, "--runner", args.runner, "--scene-host", args.scene_host,
               "--shim", args.shim, "--profile", args.profile]
    if args.build_only:
        options.append("--build-only")
    result = 0
    for script in ("camera_modes.py", "camera_idle.py"):
        wait_for_runner()
        command = [sys.executable, ROOT / "tests" / script, *options]
        if script == "camera_modes.py" and not args.build_only:
            command += ["survey", "hd", "jpeg", "heic", "pixels", "document", "picker", "cancel", "movie", "sound"]
        # Keep the invoking console so the two Python children can report
        # failures even with redirected stdout. The runner remains hidden.
        if subprocess.run(command, creationflags=subprocess.IDLE_PRIORITY_CLASS).returncode:
            result = 1
    return result


def run(args):
    os.environ.update(IPA_D3D12_WARP="1", MSYS2_ARG_CONV_EXCL="*")
    wait_for_runner()
    if args.video:
        (APP / "pattern.bgra").unlink(missing_ok=True)
    else:
        subprocess.run([PATTERN, APP / "pattern.bgra"], cwd=WORK, check=True, creationflags=IDLE)
    with tempfile.TemporaryDirectory(dir=WORK, ignore_cleanup_errors=True) as folder:
        temp = Path(folder)
        enabled_once = not args.disabled and (args.allow or args.deny or args.video)
        if args.outputs:
            for name in OUTPUTS:
                run_output(args, temp, name)
            return
        for i, enabled in enumerate([True, False, True] if args.cycle else [enabled_once]):
            run_once(args, temp, enabled, i)


def run_output(args, temp, name):
    from check_camera_preview import check
    picture = temp / f"{name}.bmp"
    preview = OUTPUTS[name] is None
    code, out, log = launch(args, temp, WORK / f"{name}.app", f"{args.profile}-{name}", "--camera-pattern", "--alert-answers", "0",
                            *(["--capture-frame", picture, "--capture-frame-count", "3", "--capture-frame-interval-ms", "600"]
                              if preview else []))
    if code:
        raise SystemExit(f"{name} exits with {code}, see {log}")
    if preview: # the first pictures can be of the time before the camera runs
        shown = 0
        for path in sorted(temp.glob(f"{name}*.bmp")):
            try:
                check(path)
                shown += 1
            except ValueError as error:
                print(f"{path.name}: {error}")
        if not shown:
            raise SystemExit(f"no picture shows the camera, see {log}")


def launch(args, temp, app, name, *options, interact=None):
    settings = temp / "display.json"
    settings.write_text(json.dumps({"profile": args.profile, "orientation": "portrait"}))
    r = args.runtime
    wait_for_runner()
    log = WORK / f"{name}.log"
    bid = plistlib.loads((app / "Info.plist").read_bytes())["CFBundleIdentifier"]
    with log.open("wb") as output:
        with subprocess.Popen([args.runner, args.scene_host, "--client-app", app, "--launchd-service",
            "com.apple.frontboard.systemappservices", "--dyld-start", "--dyld-cache",
            r / "dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e", "--shim", args.shim,
            "--static-trust-cache", r / "references/kernel-21D61/StaticTrustCache.img4",
            "--cryptex-trust-cache", r / "compatibility/restore-21D61/087-41301-059.dmg.trustcache",
            "--display-settings", settings, "--device-state", temp / "state", "--hidden-window",
            "--fast-faults", "--mute-audio", "--host-cache", WORK / "host-cache", "--exec-timeout-ms", "90000",
            *options, "--", bid], stdout=output, stderr=subprocess.STDOUT, creationflags=IDLE) as p:
            if interact:
                interact(p, log)
    out = log.read_text(encoding="utf8", errors="replace")
    print("\n".join(line for line in out.splitlines() if line.startswith(("camera ", "pattern "))))
    return p.returncode, out, log


def run_once(args, temp, enabled, i):
    case = "cycle" if args.cycle else "deny" if args.deny else "allow" if enabled else "off"
    code, out, log = launch(args, temp, APP, f"{args.profile}-{case}-{i}",
                            *(["--camera-pattern", "--alert-answers", "1" if args.deny else "0"] if enabled else []))
    before = "camera before=0" if enabled else "camera before=2"
    after = "camera callback=1 after=3" if enabled and not args.deny else "camera callback=0 after=2"
    expected = f"camera devices={2 if enabled else 0} consistent=1"
    checks = [before, after, expected, "camera discovery=1 external=0"]
    if not args.video:
        checks.append("pattern vision=1 result=CAMERA-2220 error=0")
    elif enabled and not args.deny:
        if args.interruption:
            checks.append("camera interruption OK")
        checks.extend(["camera video OK", *(f"camera pass={n} frames=" for n in range(3))])
    elif "camera starting" in out or "camera video OK" in out:
        raise SystemExit(f"unexpected video start, see {log}")
    if code or not all(s in out for s in checks):
        raise SystemExit(f"unexpected camera results, see {log}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--build-only", action="store_true")
    parser.add_argument("--video", action="store_true", help="build/run the VideoDataOutput test without a file fixture")
    answer = parser.add_mutually_exclusive_group()
    answer.add_argument("--deny", action="store_true", help="request the pattern and deny access")
    answer.add_argument("--allow", action="store_true", help="grant access to the pattern")
    answer.add_argument("--disabled", action="store_true", help="omit the camera switch even with a video probe")
    answer.add_argument("--outputs", action="store_true", help="the picture of a preview layer, a QR code and a JPEG (built with --video)")
    answer.add_argument("--modes", action="store_true", help="formats, stills, pixels, scanner, picker, movies and idle checks")
    answer.add_argument("--cycle", action="store_true", help="check on, off, on with a single persistent device state")
    parser.add_argument("--profile", choices=("iphone13", "ipad"), default="iphone13")
    parser.add_argument("--runtime", type=Path, default=ROOT / ".build")
    parser.add_argument("--runner", type=Path, default=ROOT / ".build/native/Release/ipa-runner.exe")
    parser.add_argument("--scene-host", type=Path, default=ROOT / ".build/native-guest/SceneHost.app")
    parser.add_argument("--shim", type=Path, default=ROOT / ".build/native-guest/IPAShim.dylib")
    parser.add_argument("--interruption", action="store_true", help="also exercise the test SceneHost background cycle")
    args = parser.parse_args()
    if args.interruption or args.outputs:
        args.video = True
    WORK.mkdir(parents=True, exist_ok=True)
    if args.modes:
        raise SystemExit(run_modes(args))
    if args.build_only:
        build(args.video, args.interruption)
    else:
        run(args)
