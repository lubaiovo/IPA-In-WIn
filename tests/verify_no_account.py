"""Probe a signed sample on a fresh device with no accounts and no network."""
import argparse
import ctypes
import json
import os
from pathlib import Path
import plistlib
import re
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from build_native_dyld_sample import build_system_sample, entitle
from build_native_samples import SDK, THEOS

NAME = "NativeNoAccount"
BUNDLE = "dev.ipaworkbench.native.nativenoaccount"
FRAMEWORKS = """UIKit Foundation AdSupport AppTrackingTransparency AuthenticationServices CallKit CloudKit Contacts
CoreBluetooth CoreLocation CoreMotion CoreNFC DeviceCheck EventKit GameKit HealthKit HomeKit Intents
LocalAuthentication Speech StoreKit UserNotifications""".split()
USES = """NSUserTracking NSLocationWhenInUse NSContacts NSCalendars NSCalendarsFullAccess NSSpeechRecognition
NSBluetoothAlways NSBluetoothPeripheral NSFaceID NSMotion NSHealthShare NSHealthUpdate NSHomeKit NSSiri NFCReader""".split()
GROUPS = {
    "idle": "",
    "store": "pay products restore refresh review",
    "game": "authenticate leaders achievements match",
    "cloud": "identity kvs url account fetch",
    "auth": "apple passkey",
    "web": "web",
    "device": "tracking idfa device attest",
    "notifications": "push notify settings schedule pending",
    "apns": "push",
    "sensors": "location locate motion steps bluetooth",
    "nfc": "nfc",
    "nfc-tree": "nfc",
    "privacy": "contacts calendar call biometrics owner speech",
    "siri": "siri",
    "burst": "burst",
    "health": "health",
    "home": "home",
    "swift": "products2 entitlements appTransaction updates",
}

# Absence of an account and failure to contact a service are different. Keep
# the actual domain and code for review, but reject any unexpected grants.
EXPECTED = {
    "burst": "16 denied",
    "pay": r"can=1", "products": r"products=0 invalid=1|.+/-?\d+.*", "restore": r".+/-?\d+.*|finished",
    "refresh": r".+/-?\d+.*", "review": "returned",
    "authenticate": r"signedIn=0 page=0 .+/-?\d+.*", "leaders": "count=0 .*",
    "achievements": "count=0 .*", "match": r"match=0 .+/-?\d+.*",
    "identity": "token=0", "kvs": r"sync=[01]", "url": "url=0",
    "account": r"status=3 ok|status=0 .+/-?\d+.*", "fetch": r"record=0 .+/-?\d+.*",
    "apple": r".+/-?\d+.*", "passkey": r".+/-?\d+.*", "web": r"url=0 .+/1",
    "tracking": "status=[12]", "idfa": "zero=1",
    "device": r"supported=[01] token=0 .+/-?\d+.*", "attest": r"supported=[01] key=0 .+/-?\d+.*",
    "push": r".+/-?\d+.*", "notify": "granted=0 ok", "settings": "status=1",
    "schedule": "ok", "pending": "later=1", "location": "auth=2 enabled=[01]", "locate": "kCLErrorDomain/1",
    "motion": "accelerometer=0 gyro=0 device=0 steps=0", "steps": r"data=0 .+/-?\d+.*",
    "bluetooth": "state=2 auth=[12]", "nfc": "available=0",
    "contacts": "granted=0 .*", "calendar": "granted=0 .*", "call": r".+/-?\d+.*",
    "biometrics": "can=0 com.apple.LocalAuthentication/-5", "owner": "success=0 com.apple.LocalAuthentication/-5",
    "siri": "status=[12]", "speech": "status=[12]", "health": r"available=[01] completed=[01] .*",
    "home": "auth=[123] homes=0", "products2": r"products=0|.+/-?\d+ .*",
    "entitlements": "count=0", "appTransaction": r"unverified .*|.+/-?\d+ .*", "updates": "cancelled",
}


def build(out, swift):
    extra = []
    if swift:
        swift_root = THEOS / "toolchains/swift"
        compiler = swift_root / "toolchain/bin/swiftc.exe"
        env = dict(os.environ, PATH=str(swift_root / "runtime/bin") + os.pathsep + os.environ["PATH"],
                   LOCALAPPDATA=str(out), XDG_CACHE_HOME=str(out), CLANG_MODULE_CACHE_PATH=str(out / "modules"))
        obj = out / "store.o"
        subprocess.run([compiler, "-target", "arm64-apple-ios16.0", "-sdk", SDK, "-parse-as-library", "-O",
                        "-module-cache-path", out / "modules", "-runtime-compatibility-version", "none",
                        "-Xfrontend", "-disable-autolinking-runtime-compatibility",
                        "-Xfrontend", "-disable-autolinking-runtime-compatibility-dynamic-replacements",
                        "-c", ROOT / "samples/native/no_account_store.swift", "-o", obj], check=True, env=env)
        extra = ["-DSTORE_SWIFT", str(obj), "-L" + str(SDK / "usr/lib/swift"), "-lswiftCore", "-lswift_Concurrency"]
    return build_system_sample(NAME, "no_account.m", "-target", "arm64-apple-ios16.0", "-fobjc-arc", "-lobjc",
                               "-Wno-deprecated-declarations", *(x for f in FRAMEWORKS for x in ("-framework", f)),
                               *extra, output_dir=out)


def configure(app, group, probes):
    info = app / "Info.plist"
    info.write_bytes(plistlib.dumps(plistlib.loads(info.read_bytes()) | {
        use + "UsageDescription": "Check the permission response on a device without an account." for use in USES
    } | {"Probes": probes, "MinimumOSVersion": "16.0"}))
    cloud = ["iCloud." + BUNDLE]
    rights = {
        "com.apple.developer.icloud-container-identifiers": cloud,
        "com.apple.developer.ubiquity-container-identifiers": cloud,
        "com.apple.developer.icloud-services": ["CloudKit", "CloudDocuments"],
        "com.apple.developer.ubiquity-kvstore-identifier": "TESTLOCAL1." + BUNDLE,
        "com.apple.developer.icloud-container-environment": "Development",
        "com.apple.developer.game-center": True,
        "com.apple.developer.applesignin": ["Default"],
        "com.apple.developer.associated-domains": ["webcredentials:example.invalid"],
        "com.apple.developer.devicecheck.appattest-environment": "development",
        "com.apple.developer.healthkit": True,
        "com.apple.developer.homekit": True,
        "com.apple.developer.siri": True,
        "com.apple.developer.nfc.readersession.formats": ["NDEF"],
    }
    if group == "apns":
        rights["aps-environment"] = "development"
    entitle(app, BUNDLE, rights)


def memory(process):
    # PROCESS_MEMORY_COUNTERS_EX (two DWORDs, then nine SIZE_Ts).
    class Counters(ctypes.Structure):
        _fields_ = [("size", ctypes.c_uint32), ("faults", ctypes.c_uint32), ("data", ctypes.c_size_t * 9)]
    counts = Counters()
    counts.size = ctypes.sizeof(counts)
    if ctypes.windll.psapi.GetProcessMemoryInfo(ctypes.c_void_p(int(process._handle)), ctypes.byref(counts), counts.size):
        return [round(counts.data[i] / 1048576, 1) for i in (1, 8)]  # working set, private bytes


def run(args, app, group, probes):
    root, out = args.build_root, args.out
    guest, release = root / "native-guest", root / "native/Release"
    folder = out / (group + "-" + str(time.time_ns()))
    folder.mkdir()
    settings = folder / "display.json"
    profile = "iphone_max" if group == "nfc-tree" else "iphone13"
    settings.write_text(json.dumps({"profile": profile, "languages": ["en"], "region": "US"}))
    cmd = [args.runner, guest / args.guest / "SceneHost.app", "--client-app", app, "--dyld-start",
           "--dyld-cache", root / "dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e",
           "--launchd-service", "com.apple.frontboard.systemappservices", "--shim", guest / f"IPAShim-{args.guest}.dylib",
           "--hidden-window", "--mute-audio", "--fast-faults", "--host-cache", out / "cache",
           "--static-trust-cache", release / "StaticTrustCache.img4", "--cryptex-trust-cache", release / "cryptex.trustcache",
           "--display-settings", settings, "--device-state", folder / "device", "--exec-timeout-ms", "65000",
           "--report", folder / "report.json"]
    if group == "nfc-tree":
        cmd += ["--device-tree", release / "DeviceTree.d84ap"]
    cmd += ["--", BUNDLE]
    print(folder, flush=True)
    marks, answers, timeouts = {}, {}, []
    start = time.monotonic()
    with (folder / "run.log").open("wb") as log, subprocess.Popen(
            cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, creationflags=subprocess.CREATE_NO_WINDOW,
            env=dict(os.environ, IPA_TRACE_SERVICE_STOP="1", IPA_SERVICES_AHEAD="0")) as process:
        for raw in process.stdout:
            log.write(raw)
            line = raw.decode("utf8", "replace").strip()
            if line == "begin web":
                from verify_web_pages import NOT_NOW, Window
                window = Window(process, log.name, time.monotonic() + 4)
                time.sleep(1.5)
                window.click(*NOT_NOW)
            if line.startswith(("begin ", "reply ", "timeout ", "probe ", "home ", "transactions ")):
                marks[line] = [round(time.monotonic() - start, 3), memory(process)]
                print(line, marks[line], flush=True)
            if m := re.fullmatch(r"reply (\w+) ([\d.]+) (.*)", line):
                answers.setdefault(m[1], []).append([float(m[2]), m[3]])
            if line.startswith("timeout "):
                timeouts.append(line)
        code = process.wait()
    failures = timeouts + [name for name in probes if name not in answers]
    for name, replies in answers.items():
        elapsed, text = replies[0]
        # The five CoreNFC retry sleeps alone cost 1500 ms on a lookup miss.
        if not re.fullmatch(EXPECTED[name], text) or elapsed >= (1500 if name == "nfc" else 6000):
            failures.append(f"{name} {elapsed} ms {text}")
        if name == "burst" and len(replies) != 1:
            failures.append("duplicate or invalid reply")
    report = folder / "report.json"
    jobs = json.loads(report.read_bytes()).get("service_shutdown", {}).get("jobs", []) if report.exists() else []
    services = [job["label"] for job in jobs]
    failures.extend(job["label"] for job in jobs if job["fault"] or job["deadline_kill"] or job["unscheduled"])
    if not jobs:
        failures.append("no job report")
    on_demand = {"com.apple.gamed": "authenticate", "com.apple.assistantd": "siri",
                 "com.apple.nfcd": "nfc", "com.apple.siri.context.service": "siri"}
    requested = {"siri", "nfc"} if group == "burst" else set(probes)
    for service, probe in on_demand.items():
        if services.count(service) > 1 or (service in services and probe not in requested):
            failures.append("unexpected launch " + service)
    if code or "probe finished" not in marks:
        failures.append(f"exit={code} finished={'probe finished' in marks}")
    result = dict(group=group, answers=answers, marks=marks, services=services, failures=failures, exit=code)
    (folder / "results.json").write_text(json.dumps(result, indent=2))
    if failures:
        print("FAIL", failures, flush=True)
    return not failures


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-root", type=Path, default=ROOT / ".build")
    parser.add_argument("--runner", type=Path)
    parser.add_argument("--guest", default="s596")
    parser.add_argument("--out", type=Path, default=ROOT / ".build/no-account")
    parser.add_argument("--build-only", action="store_true")
    parser.add_argument("--reuse", action="store_true")
    parser.add_argument("--objc-only", action="store_true")
    parser.add_argument("--groups", nargs="+", choices=GROUPS)
    args = parser.parse_args()
    args.out = args.out.resolve()
    args.out.mkdir(parents=True, exist_ok=True)
    args.runner = args.runner or args.build_root / f"native/Release/ipa-runner-{args.guest}.exe"
    app = args.out / (NAME + ".app") if args.reuse else build(args.out, not args.objc_only)
    if args.build_only:
        sys.exit(0)
    passed = True
    for group in args.groups or GROUPS:
        if args.objc_only and group == "swift":
            continue
        probes = GROUPS[group].split()
        configure(app, group, probes)
        passed &= run(args, app, group, probes)
    sys.exit(0 if passed else 1)
