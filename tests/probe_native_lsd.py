"""Diagnostic only: launch the real 21D61 LS services with the staged pair."""
import os
from pathlib import Path
import plistlib
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from build_native_dyld_sample import build_system_sample
from build_scene_host import build as build_scene_host


def main():
    host = build_scene_host(ROOT / ".build/native-tests/kernel/SceneHost.app")
    app = build_system_sample("NativeLaunchServices", "launch_services.m", "-framework", "UIKit", "-framework",
                              "Foundation", "-framework", "UniformTypeIdentifiers", "-lobjc", "-fobjc-arc")
    path = app / "Info.plist"
    info = plistlib.loads(path.read_bytes())
    info.update(CFBundleURLTypes=[dict(CFBundleURLName="Probe", CFBundleURLSchemes=["wb-ls-own"])],
                LSApplicationQueriesSchemes=["wb-ls-own", "wb-ls-unknown"],
                UTExportedTypeDeclarations=[dict(UTTypeIdentifier="dev.ipaworkbench.lsprobe",
                                                 UTTypeConformsTo=["public.data"],
                                                 UTTypeTagSpecification={"public.filename-extension": ["wblsprobe"]})])
    path.write_bytes(plistlib.dumps(info))
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
        result = subprocess.run([ROOT / ".build/native/Release/ipa-runner-staged.exe", host, "--client-app", app,
                               "--dyld-cache", ROOT / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e",
                               "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                               "--device-state", Path(directory) / "device", "--shim", ROOT / ".build/native-guest/IPAShim-staged.dylib",
                               "--hidden-window", "--mute-audio", "--exec-timeout-ms", "90000", *sys.argv[1:],
                               "--", info["CFBundleIdentifier"]], env=dict(os.environ, IPA_DIAG_LSD="1"),
                              cwd=ROOT, timeout=150, stdout=subprocess.PIPE)
        sys.stdout.buffer.write(result.stdout)
        lines = result.stdout.splitlines()
        return result.returncode or int(b"LS own=1 unknown=0" not in lines or b"LS proxy=1 declared=1" not in lines)


if __name__ == "__main__":
    sys.exit(main())
