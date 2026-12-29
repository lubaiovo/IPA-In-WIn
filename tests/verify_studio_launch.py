"""Qt offscreen drag/drop and double-click through to the real scene host."""
import argparse
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import zipfile

from verify_plane_reuse import inspect_planes

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from build_native_dyld_sample import build_system_sample
from dev.stage_metal_tools import stage


def digest(path):
    with path.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def studio_parser(description):
    parser = argparse.ArgumentParser(description=description)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--runner", type=Path, default=ROOT / ".build/native/Release/ipa-runner.exe")
    parser.add_argument("--shim", type=Path, default=ROOT / ".build/native-guest/IPAShim.dylib")
    parser.add_argument("--scene-host", type=Path, default=ROOT / ".build/native-guest/SceneHost.app")
    parser.add_argument("--qt", type=Path, default=ROOT / ".build/native-deps/qt")
    return parser


def prepare(args):
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    probe = ROOT / ".build/studio-launch-probe/StudioLaunchProbe.exe"
    runner, shim, scene = (p.resolve() for p in (args.runner, args.shim, args.scene_host))
    work = out / "测试 库"
    (work / "src").mkdir(parents=True)
    (work / "app/apps").mkdir(parents=True)
    (work / ".studio-launch-fixture").touch()
    shutil.copyfile(ROOT / "src/display_profiles.json", work / "src/display_profiles.json")
    (work / "app/settings.json").write_text(json.dumps(dict(profile="iphone13", orientation="portrait",
                                                           refresh_hz=60)), encoding="utf8")
    # Match the player's standard layout without modifying published files.
    build = work / ".build"
    native = build / "native/Release"
    native.mkdir(parents=True)
    shutil.copyfile(runner, native / "ipa-runner.exe")
    for name in ("WARP", "D3D12"):
        shutil.copytree(runner.parent / name, native / name)
    for name in ("DeviceTree.d84ap", "sysctl-21D61.tsv", "StaticTrustCache.img4", "cryptex.trustcache"):
        shutil.copyfile(runner.parent / name, native / name)
    # metal_library.cpp uses the adjacent runtime layout outside the dev build.
    tools = stage(native, out / "shader-check")
    guest = build / "native-guest"
    shutil.copytree(scene, guest / "SceneHost.app")
    shutil.copyfile(shim, guest / "IPAShim.dylib")
    sources = {"runner": runner, "shim": shim, "scene": scene / "SceneHost", "probe": probe,
               "warp": native / "WARP/d3d10warp.dll"}
    return out, work, sources, tools


@contextmanager
def environment(work, qt):
    import _winapi
    qt = qt.resolve()
    env = dict(os.environ, QT_QPA_PLATFORM="offscreen", QT_PLUGIN_PATH=str(qt / "plugins"),
               PATH=str(qt / "bin") + os.pathsep + os.environ["PATH"], IPA_D3D12_WARP="1")
    # Only link the shared system images. Keep all mutable state private.
    link = work / ".build/dyld-cache"
    _winapi.CreateJunction(str((ROOT / ".build/dyld-cache").resolve()), str(link))
    try:
        yield env
    finally:
        # Remove just the test junction, never recurse into its target.
        if os.path.isjunction(link):
            link.rmdir()


def main():
    args = studio_parser(__doc__).parse_args()
    out, work, sources, tools = prepare(args)
    native = work / ".build/native/Release"
    guest = work / ".build/native-guest"
    app = build_system_sample("NativePlaneReuse", "plane_reuse.m", *(
        "-framework UIKit -framework Foundation -framework QuartzCore -framework Metal "
        "-framework CoreGraphics -lobjc -fobjc-arc").split(), output_dir=out / "sample")
    ipa = out / "图层 测试.ipa"
    with zipfile.ZipFile(ipa, "x", zipfile.ZIP_DEFLATED) as package:
        for name in (app.stem, "Info.plist"):
            package.write(app / name, "Payload/" + app.name + "/" + name)
    sources.update(ipa=ipa, binary=app / app.stem)
    hashes = {name: digest(path) for name, path in sources.items()}
    report = dict(hashes=hashes, passed=False)

    def save():
        (out / "result.json").write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf8")

    save()
    with environment(work, args.qt) as env:
        with (out / "studio.log").open("xb") as log:
            proc = subprocess.run([sources["probe"], work, ipa], cwd=work, env=env, stdout=log, stderr=log,
                                  timeout=185, creationflags=subprocess.CREATE_NO_WINDOW)
    report["exit"] = proc.returncode
    save()
    if proc.returncode:
        raise RuntimeError(f"Studio probe failed ({proc.returncode}), see {out / 'studio.log'}")
    launch = json.loads((work / "launch.json").read_bytes())
    logs = work / "app/logs"
    reports = list(logs.glob("studio-*.json"))
    if len(reports) != 1:
        raise RuntimeError("expected one runner report")
    shutil.copyfile(reports[0], logs / "run.json")
    result = json.loads(reports[0].read_bytes())
    client = result["client"]
    pixels_ok, report["pixels"] = inspect_planes(logs)
    report["frames"] = client["presented_frames"]
    expected = work / "app/installed/apps" / ipa.stem / app.name
    report["checks"] = dict(
        tools=all(digest(native / name)==expected_hash for name, expected_hash in tools.items()),
        unchanged=all(digest(path)==hashes[name] for name, path in sources.items()),
        installed=Path(launch["installed"]).samefile(expected) and digest(expected / app.stem)==hashes["binary"],
        original=Path(launch["source"]).samefile(ipa),
        runner=Path(launch["program"]).samefile(native / "ipa-runner.exe") and
               digest(native / "ipa-runner.exe")==hashes["runner"],
        guest=digest(guest / "SceneHost.app/SceneHost")==hashes["scene"] and
              digest(guest / "IPAShim.dylib")==hashes["shim"],
        offline=result["network_enabled"] is False, activation=launch["activations"]==1,
        completed=launch["exit"]==0 and client["exit_code"]==0 and not client["fault"] and
                  not result["server"]["fault"] and "plane changes complete" in client["stdout"],
        pixels=pixels_ok)
    report["passed"] = all(report["checks"].values())
    save()
    if not report["passed"]:
        raise RuntimeError(report["checks"])
    print("PASS Studio drop, double click, installed guest and 17 visible states", report["frames"], "presents")


if __name__ == "__main__":
    main()
