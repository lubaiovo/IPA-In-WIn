"""Install two independently compiled versions with Studio, then verify data continuity offline."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import shutil
import subprocess
import sys
import tempfile
import zipfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from build_native_dyld_sample import build_system_sample


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--runner", type=Path, default=ROOT / ".build/native/Release/ipa-runner.exe")
    cli.add_argument("--shim", type=Path, default=ROOT / ".build/native-guest/IPAShim.dylib")
    cli.add_argument("--studio", type=Path, default=ROOT / "app/IPAStudio/IPAStudio.exe")
    cli.add_argument("--out", type=Path, required=True)
    args = cli.parse_args()
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    cache = ROOT / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e"
    runner, shim, studio = (p.resolve() for p in (args.runner, args.shim, args.studio))
    artifacts = {"runner": runner, "shim": shim, "studio": studio}
    report = {"artifacts": {k: digest(v) for k, v in artifacts.items()}, "packages": {}, "runs": [],
              "passed": False}

    def save():
        (out / "result.json").write_text(json.dumps(report, indent=2), encoding="utf8")

    def execute(tag, command):
        proc = subprocess.run(command, cwd=ROOT, capture_output=True, timeout=90,
                              env=dict(os.environ, QT_QPA_PLATFORM="offscreen", IPA_D3D12_WARP="1"),
                              creationflags=subprocess.CREATE_NO_WINDOW)
        (out / f"{tag}.log").write_bytes(proc.stdout + proc.stderr)
        if proc.returncode:
            raise RuntimeError(f"{tag} failed, exit {proc.returncode}, see {out / (tag + '.log')}")
        return proc.stdout

    save()
    with tempfile.TemporaryDirectory(dir=out) as temp:
        work = Path(temp)
        (work / "src").mkdir()
        shutil.copyfile(ROOT / "src/display_profiles.json", work / "src/display_profiles.json")
        archives = work / "app/apps"
        archives.mkdir(parents=True)
        installed = {}
        original = {}
        common = "dev.ipaworkbench.versionstate"
        for label, version, bundle in (("v1", 1, common), ("v2", 2, common), ("peer", 2, common + ".peer")):
            app = build_system_sample("NativeState" + label, "version_state.m", f"-DBUILD_NUMBER={version}",
                                      "-framework", "Foundation", "-framework", "Security", "-fobjc-arc")
            info = plistlib.loads((app / "Info.plist").read_bytes())
            info.update(CFBundleIdentifier=bundle, CFBundleVersion=str(version),
                        CFBundleShortVersionString=f"{version}.0")
            archive = archives / f"{label}.ipa"
            with zipfile.ZipFile(archive, "w", zipfile.ZIP_DEFLATED) as z:
                prefix = "Payload/" + app.name + "/"
                z.write(app / app.stem, prefix + app.stem)
                z.writestr(prefix + "Info.plist", plistlib.dumps(info))
                z.writestr(prefix + "version.txt", str(version))
            original[archive] = digest(archive)
            binary = digest(app / app.stem)
            report["packages"][label] = {"ipa": original[archive], "binary": binary, "version": version}
            installed[label] = (work / "app/installed/apps" / label / app.name, version, bundle)

        if report["packages"]["v1"]["binary"] == report["packages"]["v2"]["binary"]:
            raise RuntimeError("the two builds must differ")
        execute("studio", [studio, "--workspace", work, "--self-test"])
        for label, (path, _, _) in installed.items():
            if digest(path / path.stem) != report["packages"][label]["binary"]:
                raise RuntimeError("installation changed the executable")
        save()
        homes = {}
        # Each step is a new process. The same app ID has different filenames,
        # binaries and resources. The other app uses identical preference keys.
        for label, device, before, after in (
                ("v1", "a", "-", "first"), ("v1", "a", "first", "-"),
                ("peer", "a", "-", "peer"), ("v2", "b", "-", "other-device"),
                ("v2", "a", "first", "updated"), ("v2", "a", "updated", "-"),
                ("peer", "a", "peer", "-"), ("v2", "b", "other-device", "-"),
                ("v1", "a", "updated", "-")):
            path, version, bundle = installed[label]
            tag = f"{len(report['runs'])+1:02d}-{label}-{device}"
            output = execute(tag, [runner, path, "--dyld-cache", cache, "--dyld-start", "--mute-audio", "--shim", shim,
                                   "--device-state", work / "devices" / device, "--host-cache", work / "cache",
                                   "--fast-faults", "--exec-timeout-ms", "25000", "--", bundle, before, after])
            match = re.search(rb"build=(\d+) home=([A-Fa-f0-9-]{36}) verified", output)
            if not match or int(match[1]) != version:
                raise RuntimeError(f"{tag}: missing version/container verification")
            group = (device, bundle)
            if homes.setdefault(group, match[2]) != match[2] or len(set(homes.values())) != len(homes):
                raise RuntimeError(f"{tag}: unstable or shared application container")
            report["runs"].append({"package": label, "device": device, "fresh": before == "-",
                                   "write": after != "-", "passed": True})
            save()
            print("PASS", tag, flush=True)
        if any(digest(p) != expected for p, expected in original.items()):
            raise RuntimeError("an input IPA changed")
        if any(digest(p) != report["artifacts"][k] for k, p in artifacts.items()):
            raise RuntimeError("the runtime changed during verification")
        report.update(passed=True, containers=len(homes), originals_unchanged=True)
        save()
        print("Verified 9 launches across two builds, another bundle and a second device")


if __name__ == "__main__":
    main()
