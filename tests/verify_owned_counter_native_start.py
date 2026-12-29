#!/usr/bin/env python3
"""Try the current native SceneHost launch on the Studio-installed, owned counter.

Starts a pinned staged copy with normal verification kept enabled, in a fresh
offline hidden workspace. Reports process observations without equating a launch
attempt or frame count to successful guest execution.
"""

import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess

from verify_owned_counter_journey import (
    APP, BUNDLE, PIN, ROOT, SOURCE, checked_out, digest, no_reparse, owned_payload, require,
    studio_import, write_json,
)

STAGED = ROOT / ".build" / "local-studio" / "s194n" / ".build"
CACHE = ROOT / ".build" / "dyld-cache" / "iPhone16,2-21D61" / "dyld_shared_cache_arm64e"
ARTIFACTS = {
    "native/Release/ipa-runner.exe": "150c519a78625c73bfcce8cb18b252f1e656368d9ba302e32ed5de4a12e80dc4",
    "native-guest/IPAShim.dylib": "4a586f691eda630d5ad76f3a1e3b9dd71b531100943e3c4de69667298cbf84ac",
}


def copy_local_tree(source, dest):
    no_reparse(source)
    for folder, dirs, files in os.walk(source, followlinks=False):
        for name in dirs + files:
            no_reparse(Path(folder) / name)
    shutil.copytree(source, dest)


def sanitize_scope(out):
    env = {key: value for key, value in os.environ.items()
           if not key.upper().startswith("IPA_") and key.upper() not in ("PYTHONPATH", "PYTHONHOME")}
    env.update(QT_QPA_PLATFORM="offscreen", IPA_D3D12_WARP="1", PYTHONUTF8="1", PYTHONDONTWRITEBYTECODE="1",
               TEMP=str(out / "tmp"), TMP=str(out / "tmp"))
    return env


def inspect_observation(out, returncode):
    native_report = out / "native-report.json"
    facts = dict(exit=returncode, report_exists=native_report.is_file(),
                 captured_frames=len(list(out.glob("frame*.bmp"))), guest_execution="unconfirmed")
    if facts["report_exists"]:
        raw = json.loads(native_report.read_bytes())
        result = raw.get("result") or {}
        facts.update(runtime_status=result.get("status"), runtime_error=result.get("error"))
        client = raw.get("client") or {}
        server = raw.get("server") or {}
        facts.update(client_exit=client.get("exit_code"), client_frames=client.get("presented_frames"),
                     client_fault=client.get("fault"), server_fault=server.get("fault"),
                     network_enabled=raw.get("network_enabled"), audio_muted=client.get("audio_muted"))
    return facts


def observation_exit(report):
    # This probe records an attempt only; an observed frame is not execution proof.
    return 2 if (report["captured_frames"] > 0 and not report.get("runtime_error")
                 and not report.get("client_fault") and not report.get("server_fault")) else 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    destination = parser.add_mutually_exclusive_group(required=True)
    destination.add_argument("--out", type=Path, help="new isolated output for one actual attempt")
    destination.add_argument("--inspect-existing", type=Path, help="read an existing attempt without starting anything")
    args = parser.parse_args()
    require(os.name == "nt", "expected Windows test workstation")
    if args.inspect_existing:
        out = checked_out(args.inspect_existing)
        no_reparse(out)
        archived = json.loads((out / "observation.json").read_bytes())
        report = inspect_observation(out, archived["exit"])
        print(json.dumps(report, ensure_ascii=True))
        return observation_exit(report)
    out = checked_out(args.out)
    for p in (SOURCE.parent.parent, SOURCE.parent, SOURCE, STAGED.parent.parent, STAGED.parent,
              STAGED, STAGED / "native", CACHE.parent.parent, CACHE.parent, CACHE):
        no_reparse(p)
    payload = owned_payload(SOURCE)
    for rel, pin in ARTIFACTS.items():
        require(digest(STAGED / rel) == pin, "staged runtime digest mismatch")
    out.mkdir(exist_ok=False)
    for name in ("incoming", "tmp"):
        (out / name).mkdir()
    env = sanitize_scope(out)
    shutil.copyfile(SOURCE, out / "incoming" / SOURCE.name)
    imported = studio_import(out, env, payload)
    installed = out / "studio" / "app" / "installed" / "apps" / SOURCE.stem / APP
    require(digest(installed / "ProbeCounter") == payload["ProbeCounter"], "installed executable digest mismatch")
    build = out / "studio" / ".build"
    copy_local_tree(STAGED / "native" / "Release", build / "native" / "Release")
    copy_local_tree(STAGED / "native-guest", build / "native-guest")
    for rel, pin in ARTIFACTS.items():
        require(digest(build / rel) == pin, "copied runtime digest mismatch")
    runner = build / "native" / "Release" / "ipa-runner.exe"
    scene = build / "native-guest" / "SceneHost.app"
    settings = out / "display.json"
    write_json(settings, dict(profile="iphone13", orientation="portrait", refresh_hz=60))
    cmd = [str(runner), str(scene), "--client-app", str(installed), "--dyld-cache", str(CACHE),
           "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
           "--shim", str(build / "native-guest" / "IPAShim.dylib"), "--strict-signatures", "--hidden-window",
           "--mute-audio", "--device-state", str(out / "isolated-device"),
           "--host-cache", str(out / "isolated-host-cache"), "--display-settings", str(settings),
           "--report", str(out / "native-report.json"), "--capture-frame", str(out / "frame.bmp"),
           "--capture-frame-count", "3", "--frame-timings", str(out / "timing.csv"),
           "--exec-timeout-ms", "24000", "--", BUNDLE]
    identity = dict(package_sha256=PIN, installed_executable_sha256=payload["ProbeCounter"],
                    scene_sha256=digest(scene / "SceneHost"), staged_artifacts=ARTIFACTS,
                    cpp_import=imported, strict_verification=True, offline=True,
                    launched_via="native SceneHost entry, not Studio double-click")
    write_json(out / "test-input.json", identity)
    returncode = None
    with (out / "native-console.log").open("xb") as log:
        try:
            proc = subprocess.run(cmd, cwd=out / "studio", env=env, stdin=subprocess.DEVNULL, stdout=log,
                                  stderr=subprocess.STDOUT, timeout=70,
                                  creationflags=subprocess.CREATE_NO_WINDOW | subprocess.IDLE_PRIORITY_CLASS)
            returncode = proc.returncode
        except subprocess.TimeoutExpired:
            print("Owned process timed out at the outer wall limit")
    report = inspect_observation(out, returncode)
    write_json(out / "observation.json", {**identity, **report})
    print(json.dumps(report, ensure_ascii=True))
    return observation_exit(report)


if __name__ == "__main__":
    raise SystemExit(main())
