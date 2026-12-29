"""Verify real dyld startup injection in an ordinary app and the published Studio manager.

--studio 换成另一个界面程序，例如还没有替换正式版的候选。
--workspace 换成另一个装有运行器和系统文件的目录，例如准备好系统文件的发布包，这样不碰正式的应用库。
"""
import argparse
import os
from pathlib import Path
import plistlib
import subprocess
import sys
import zipfile
import hashlib

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from build_native_dyld_sample import build_system_sample
from build_native_samples import VARIANTS, clang, run


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--studio", type=Path, default=ROOT / "app/IPAStudio/IPAStudio.exe")
    parser.add_argument("--workspace", type=Path, default=ROOT)
    options = parser.parse_args()
    studio, workspace = options.studio.resolve(strict=True), options.workspace.resolve(strict=True)
    fixtures = ROOT / ".build/native-tests/studio-debug"
    fixtures.mkdir(parents=True, exist_ok=True)
    host = build_system_sample("StudioDebugHost", "studio_debug_host.m", "-framework", "Foundation", "-fobjc-arc")
    plist = plistlib.loads((host / "Info.plist").read_bytes())
    with zipfile.ZipFile(fixtures / "probe.ipa", "w") as archive:
        archive.writestr(f"Payload/{host.name}/Info.plist", plistlib.dumps(plist))
        archive.write(host / host.stem, f"Payload/{host.name}/{host.stem}")
    for name, value in (("Timing", 17), ("Layout", 29)):
        run(clang(VARIANTS["legacy"], "-dynamiclib", "-Wl,-no_fixup_chains", "-Wl,-adhoc_codesign",
                  "-Wl,-install_name,@rpath/" + name + ".dylib", "-DPROBE_VALUE=" + str(value),
                  "-DPROBE_NAME=studio_debug_" + name,
                  str(ROOT / "samples/native/studio_debug_plugin.c"), "-o", str(fixtures / (name + ".dylib"))))
    original = {path: hashlib.sha256(path.read_bytes()).hexdigest()
                for path in (fixtures / "probe.ipa", host / host.stem)}
    qt = ROOT / ".build/native-deps/qt"
    env = {**os.environ, "QT_QPA_PLATFORM": "offscreen", "QT_PLUGIN_PATH": str(qt / "plugins"),
           "PATH": str(qt / "bin") + os.pathsep + os.environ["PATH"]}
    subprocess.run([studio, "--workspace", workspace, "--self-test", "--test-plugin-directory", fixtures],
                   cwd=ROOT, env=env, timeout=90, check=True)
    assert all(hashlib.sha256(path.read_bytes()).hexdigest() == digest for path, digest in original.items())
    print("Dyld constructors before main, client-only injection, removal, invalid inputs, dialog and unchanged originals verified.")


if __name__ == "__main__":
    main()
