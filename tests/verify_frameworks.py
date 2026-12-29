"""Offline UIKit framework survey. Build once, then use --reuse and --groups to isolate a stop."""
import argparse
import json
import math
from pathlib import Path
import plistlib
import re
import struct
import subprocess
import sys
import time
import wave

import verify_no_account as account
from build_native_dyld_sample import build_system_sample, entitle

ROOT = account.ROOT
NAME = "NativeFrameworkSurvey"
BUNDLE = "dev.ipaworkbench.native.nativeframeworksurvey"
FRAMEWORKS = """AVFoundation BackgroundTasks CoreData CoreHaptics CoreImage CoreMotion CoreSpotlight CoreTelephony
CoreGraphics CoreMedia CoreVideo Foundation Intents MediaPlayer MessageUI MetricKit MultipeerConnectivity
NaturalLanguage NetworkExtension OSLog PDFKit QuickLookThumbnailing SafariServices SceneKit Security SpriteKit
StoreKit UIKit VideoToolbox Vision WatchConnectivity""".split()
ACCOUNT = {
    "consent": "tracking idfa notify settings", "cloud": "identity account", "store2": "entitlements",
    "device": "device location locate motion steps biometrics", "privacy": "contacts calendar health home bluetooth",
    "game": "authenticate achievements", "login": "web",
}
GROUPS = {
    "launch": "register observer submit bgLimit pending cancel", "preferences": "suite add read update reread delete absent ubiquity",
    **ACCOUNT, "hardware": "carrier hotspot activity battery", "search": "index unindex donate", "watch": "watch",
    "diagnostics": "metrics logs", "storage": "sqlite save migrate", "formats": "pdf thumbnail language",
    "images": "qr barcode ocr", "transfer": "background download", "peers": "advertise browse",
    "sound": "playing permission recorder haptics", "speak": "speechFile", "convert": "export",
    "video": "writer limit fragments codecs bars sizes threads dual writer420 soundMP4 cancelVideo export720",
    "print": "message print", "share": "share", "safari": "safari", "document": "document", "sprite": "sprite", "scene": "scene",
}
EXPECTED = account.EXPECTED | {
    "bgLimit": "replaced=1 _DASActivitySchedulerErrorDomain/4",
    "register": "registered=1", "observer": "canPay=1 transactions=0", "submit": "submitted=1 ok",
    "pending": "pending=1 match=1", "cancel": "remaining=0", "suite": "before=1 saved=7 reset=1",
    "add": "OSStatus=0 value=none", "update": "OSStatus=0 value=none", "delete": "OSStatus=0 value=none",
    "read": "OSStatus=0 value=first", "reread": "OSStatus=0 value=new", "absent": "OSStatus=-25300 value=none",
    "ubiquity": "sync=[01] page=13 removed=1", "hotspot": "network=0", "activity": "available=0 items=0 CMErrorDomain/103",
    "index": "ok", "unindex": "ok",
    "sqlite": "type=SQLite ok", "save": "saved=1 ok", "migrate": "migrated=1 rows=1 title=first ok",
    "thumbnail": "thumbnail=1 ok",
    "pdf": "pages=1 text=1 pixels=[1-9][0-9]*", "language": "language=en words=8",
    "qr": "width=[1-9][0-9]*", "barcode": "performed=1 found=1 value=Offline ok", "ocr": "performed=1 found=1 value=Offline ok",
    "background": "token=1", "download": "NSURLErrorDomain/(-1009|-1001).*", "playing": "target=1 title=Offline",
    "permission": "granted=0", "haptics": r"supported=0 engine=0 com\.apple\.CoreHaptics/-4809",
    "limit": r"submit=0 complete=0 callback=0 encoded=1",
    "fragments": "rc=0 encoded=1 errors=0 split=1",
    "codecs": r"list=0 hevc=(?:0|-12782) odd=-12782 large=-12782",
    "bars": r"rc=0 encoded=60 decoded=60 errors=0 minPSNR=\d+\.\d+",
    "sizes": r"good=6",
    "threads": r"rc=0 refused=0 encoded=64 failed=0",
    "dual": "rc=0 v=8 f=8 errors=0",
    "writer420": r"frames=6 duration=0\.250 size=192x128 audio=0",
    "soundMP4": r"frames=6 duration=0\.250 size=192x128 audio=[1-9]\d*",
    "cancelVideo": "status=4 frames=3",
    "export720": r"frames=6 duration=0\.250 size=1280x720 audio=0",
    "writer": "status=2 bytes=[1-9][0-9]* ok", "export": "status=3 bytes=[1-9][0-9]* ok",
    "speechFile": r"frames=([1-9][0-9]*) read=\1 finished ok", "share": "visible=1 dismissed", "safari": "presented=1 loaded=0",
    "document": "closed", "print": "completed=0 ok", "sprite": "frames=4 texture=1", "scene": "frames=4",
}


def build(out, swift):
    app = build_system_sample(NAME, "framework_survey.m", "-target", "arm64-apple-ios16.0", "-fobjc-arc", "-lobjc",
                              "-Wno-deprecated-declarations", *(x for f in FRAMEWORKS for x in ("-framework", f)), output_dir=out)
    info = app / "Info.plist"
    info.write_bytes(plistlib.dumps(plistlib.loads(info.read_bytes()) | {
        use + "UsageDescription": "Offline sample" for use in ("NSMotion", "NSMicrophone", "NSLocalNetwork", "NSSiri")
    } | {"BGTaskSchedulerPermittedIdentifiers": ["sample.refresh", "sample.second"], "UIBackgroundModes": ["fetch"],
         "NSBonjourServices": ["_survey._tcp", "_survey._udp"], "MinimumOSVersion": "16.0"}))
    with wave.open(str(app / "tone.wav"), "wb") as audio:
        audio.setparams((1, 2, 44100, 0, "NONE", ""))
        audio.writeframes(b"".join(struct.pack("<h", int(8000 * math.sin(i * 440 * math.tau / 44100))) for i in range(11025)))
    entitle(app, BUNDLE, {
        "com.apple.developer.ubiquity-kvstore-identifier": "TESTLOCAL1." + BUNDLE,
        "com.apple.developer.networking.wifi-info": True, "com.apple.developer.siri": True,
        "com.apple.security.application-groups": ["group.dev.ipaworkbench.survey"],
    })
    account_app = account.build(out, swift)
    account.configure(account_app, "survey", [])


def run(args, group, steps):
    folder = args.out / (group + "-" + str(time.time_ns()))
    folder.mkdir()
    guest, release = args.build_root / "native-guest", args.build_root / "native/Release"
    name, bundle = (account.NAME, account.BUNDLE) if group in ACCOUNT else (NAME, BUNDLE)
    settings = folder / "display.json"
    settings.write_text(json.dumps({"profile": "iphone13", "languages": ["en"], "region": "US"}))
    cmd = [args.runner, guest / args.guest / "SceneHost.app", "--client-app", args.out / (name + ".app"),
           "--dyld-start", "--dyld-cache", args.build_root / "dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e",
           "--launchd-service", "com.apple.frontboard.systemappservices", "--shim", guest / f"IPAShim-{args.guest}.dylib",
           "--hidden-window", "--mute-audio", "--fast-faults", "--host-cache", args.out / "cache",
           "--static-trust-cache", release / "StaticTrustCache.img4", "--cryptex-trust-cache", release / "cryptex.trustcache",
           "--display-settings", settings, "--device-state", folder / "device", "--diag-env", "STEPS=" + ",".join(steps),
           *(["--launch-services", args.launch_services] if args.launch_services and name == NAME else []),
           "--report", folder / "report.json", "--exec-timeout-ms", str(15000 + 6000 * len(steps)),
           *(["--trace-kernel"] if args.trace else []), *(["--profile", folder / "profile.bin"] if args.profile else []),
           *(["--diag-env", "SHORT_RESOURCE=1"] if args.short_resource else []), "--", bundle]
    print(folder, flush=True)
    log = folder / "run.log"
    with log.open("wb") as output, subprocess.Popen(cmd, stdout=output, stderr=subprocess.STDOUT,
                                                    creationflags=subprocess.CREATE_NO_WINDOW) as process:
        try:
            if "web" in steps:
                from verify_web_pages import Window, NOT_NOW
                window = Window(process, log, time.monotonic() + 16)
                window.wait(r"^begin web$")
                time.sleep(1.5)
                window.click(*NOT_NOW)
            process.wait(timeout=25 + 6 * len(steps))
        except (OSError, RuntimeError, subprocess.TimeoutExpired) as error:
            print(error)
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()
    text = log.read_text("utf8", errors="replace")
    results = {}
    for line in text.splitlines():
        match = re.fullmatch(r"(begin|sync|thread|reply|timeout|blocked) (\w+)(?: (.*))?", line)
        if not match or match[2] not in steps:
            continue
        field, key, value = match.groups()
        item = results.setdefault(key, {})
        item.setdefault(field, value)
        print(line, flush=True)
    failures = []
    for key, record in results.items():
        ms, _, reply = record.get("reply", "").partition(" ")
        if ("sync" not in record or not ms or float(ms) >= 6000 or "timeout" in record or "blocked" in record
                or reply.startswith("exception") or not re.fullmatch(EXPECTED.get(key, ".+"), reply)):
            failures.append(key)
    if process.returncode or "probe finished" not in text or not results:
        failures.append(f"exit={process.returncode}")
    report = folder / "report.json"
    jobs = json.loads(report.read_bytes()).get("service_shutdown", {}).get("jobs", []) if report.exists() else []
    for job in jobs:
        if job["fault"] or job["deadline_kill"] or job["unscheduled"]:
            failures.append(job["label"])
    if failures:
        print("FAIL", failures, flush=True)
    (folder / "results.json").write_text(json.dumps(dict(results=results, failures=failures, exit=process.returncode), indent=2))
    return results, failures


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-root", type=Path, default=ROOT / ".build")
    parser.add_argument("--runner", type=Path)
    parser.add_argument("--launch-services", type=Path)
    parser.add_argument("--guest", default="s620")
    parser.add_argument("--out", type=Path, default=ROOT / ".build/frameworks")
    parser.add_argument("--build-only", action="store_true")
    parser.add_argument("--reuse", action="store_true")
    parser.add_argument("--objc-only", action="store_true")
    parser.add_argument("--trace", action="store_true")
    parser.add_argument("--profile", action="store_true")
    parser.add_argument("--short-resource", action="store_true", help="exercise offline retry with a 2 s resource deadline")
    parser.add_argument("--groups", nargs="+", choices=GROUPS)
    parser.add_argument("--steps", nargs="+", help="restrict selected groups to these steps")
    parser.add_argument("--pause-file", type=Path, help="wait before starting another runner while this path exists")
    args = parser.parse_args()
    args.out = args.out.resolve()
    args.out.mkdir(parents=True, exist_ok=True)
    args.runner = args.runner or args.build_root / f"native/Release/ipa-runner-{args.guest}.exe"
    if not args.reuse:
        build(args.out, not args.objc_only)
    if args.build_only:
        sys.exit(0)
    groups = [g for g in args.groups or GROUPS if g != "store2" or not args.objc_only]
    available = {key for group in groups for key in GROUPS[group].split()}
    if not available or (args.steps and not set(args.steps) <= available):
        parser.error("select steps in the requested groups and build Swift for store2")
    # As after installation: the App is translated and gets a database of its own in the host cache.
    # The launches below find it there. A complete one is kept.
    if not args.launch_services and (set(args.steps or available) & {"submit", "bgLimit", "pending", "cancel", "ubiquity"}):
        while args.pause_file and args.pause_file.exists():
            time.sleep(60)
        guest, release = args.build_root / "native-guest", args.build_root / "native/Release"
        prepare = [args.runner, guest / args.guest / "SceneHost.app", "--precompile-app", "--mute-audio",
                   "--client-app", args.out / (NAME + ".app"),
                   "--dyld-cache", args.build_root / "dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e",
                   "--shim", guest / f"IPAShim-{args.guest}.dylib", "--fast-faults", "--host-cache", args.out / "cache",
                   "--static-trust-cache", release / "StaticTrustCache.img4", "--cryptex-trust-cache", release / "cryptex.trustcache"]
        with (args.out / f"installed-{time.time_ns()}.log").open("wb") as log:
            run_quiet = lambda command: subprocess.run(command, stdout=log, stderr=subprocess.STDOUT).returncode
            if run_quiet(prepare + ["--check"]) and (run_quiet(prepare) or run_quiet(prepare + ["--check"])):
                sys.exit("the App's own database was not built: " + log.name)
        if not (args.out / "cache/installed" / (BUNDLE + ".store/Client.id")).exists():
            sys.exit("the App has no database of its own")
    passed = True
    for group in groups:
        steps = [s for s in GROUPS[group].split() if not args.steps or s in args.steps]
        while steps:
            while args.pause_file and args.pause_file.exists():
                time.sleep(60)
            results, failures = run(args, group, steps)
            passed &= not failures
            if not results:
                break
            # A stop kills this client. Give the remaining steps a fresh device.
            steps = [s for s in steps if s not in results]
    sys.exit(0 if passed else 1)
