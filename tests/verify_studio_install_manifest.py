"""Compare complete installed contents from an isolated C++ Studio import.

Only generated, normal project-owned fixtures; no guest launch or access to a
real application library. Studio's Bundle view is cross-checked by a separate
filesystem walk against the exact expected files and directories.
"""
import argparse
from hashlib import sha256
import json
import os
from pathlib import Path, PurePosixPath
import plistlib
from random import Random
import subprocess
from zipfile import ZIP_DEFLATED, ZIP_STORED, ZipFile

from verify_owned_counter_journey import ROOT, QT, REPORTS, digest, no_reparse, require, write_json
from verify_studio_import_conflicts import APPROOT, OWNED

CASES = (
    ("xml", plistlib.FMT_XML, ZIP_STORED, "1.2.3", "41"),
    ("binary", plistlib.FMT_BINARY, ZIP_DEFLATED, "2.0.1", "42"),
)


def make_sample(path, mode, fmt, compression, version, build):
    name, _, _, _, pin = OWNED["base"]
    existing = APPROOT / (name + ".app") / name
    require(digest(existing) == pin, "owned reference executable has changed")
    bundle = "dev.ipaworkbench.installmanifest." + mode
    title = "\u00c9chantillon \u5b8c\u6574\u6027 " + mode
    info = dict(CFBundleIdentifier=bundle, CFBundleExecutable=name, CFBundleDisplayName=title,
                CFBundleName=title, CFBundleShortVersionString=version, CFBundleVersion=build,
                CFBundlePackageType="APPL", CFBundleSupportedPlatforms=["iPhoneOS"])
    contents = {
        name: existing.read_bytes(),
        "Info.plist": plistlib.dumps(info, fmt=fmt),
        "Resources/\u56fe\u6807\u548c\u6587\u672c/Caf\u00e9.txt": b"localized resources\n",
        "Resources/zero-length.bin": b"",
        "Resources/Language/Regions/Europe/fr.lproj/Localizable.strings": b'"ready" = "Pret";\n',
        "Resources/Binary/complete-block.bin": Random(412).randbytes(643 * 1024 + 3),
        "Resources/Binary/compressible.dat": b"owned predictable data\n" * 40000,
        "Frameworks/Owned.framework/Resources/Info.plist": plistlib.dumps({"CFBundleName": "Owned framework"}, fmt=fmt),
    }
    empty = "Resources/Empty Assets"
    dirs = {p.as_posix() + "/" for relative in (*contents, empty) for p in PurePosixPath(relative).parents if p.parts}
    dirs.add(empty + "/")
    prefix = "Payload/" + name + ".app/"
    with ZipFile(path, "x", compression=compression) as archive:
        archive.mkdir(prefix + empty + "/")
        for relative, data in contents.items():
            archive.writestr(prefix + relative, data)
    with ZipFile(path) as archive:
        require(archive.testzip() is None, "generated ZIP did not round-trip")
    return info, {k: sha256(v).hexdigest() for k, v in contents.items()}, dirs


def inspect(probe, case_root, mode, fmt, compression, version, build):
    case_root.mkdir()
    archive = case_root / ("\u5b8c\u6574\u5305-" + mode + ".ipa")
    info, files, dirs = make_sample(archive, mode, fmt, compression, version, build)
    archive_digest = digest(archive)
    workspace, tmp = case_root / "library", case_root / "tmp"
    (workspace / "app" / "apps").mkdir(parents=True)
    (workspace / ".studio-launch-fixture").touch()
    tmp.mkdir()
    env = dict(os.environ, QT_QPA_PLATFORM="offscreen", QT_PLUGIN_PATH=str(QT / "plugins"),
               PATH=str(QT / "bin") + os.pathsep + os.environ.get("PATH", ""), TEMP=str(tmp), TMP=str(tmp))
    with (case_root / "studio-import.log").open("xb") as log:
        proc = subprocess.run([str(probe), str(workspace), str(archive), "--inspect-import"],
                              cwd=workspace, env=env, stdout=log, stderr=subprocess.STDOUT,
                              creationflags=subprocess.CREATE_NO_WINDOW, timeout=50)
    require(proc.returncode == 0, f"{mode}: Studio import probe failed with {proc.returncode}")
    report = json.loads((workspace / "inspection.json").read_bytes())
    require(report["id"] == info["CFBundleIdentifier"] and report["version"] == version
            and report["title"] == info["CFBundleDisplayName"], "Studio metadata differs from sample")
    require(report["files"] == files and set(report["directories"]) == dirs,
            "Studio Bundle resource inventory differs from sample")

    installed = workspace / "app" / "installed" / "apps" / archive.stem / (info["CFBundleExecutable"] + ".app")
    disk_files = {}
    disk_dirs = set()
    for item in installed.rglob("*"):
        no_reparse(item)
        key = item.relative_to(installed).as_posix()
        if item.is_dir():
            disk_dirs.add(key + "/")
        else:
            disk_files[key] = digest(item)
    require(disk_files == files and disk_dirs == dirs, "filesystem inventory differs from source and Studio")
    require(plistlib.loads((installed / "Info.plist").read_bytes()) == info
            and not (workspace / "app" / "sandboxes").exists() and digest(archive) == archive_digest,
            "installed plist, untouched IPA or import-only scope did not hold")
    return dict(format=mode, files=len(files), directories=len(dirs), version=version, build=build,
                ipa_sha256=archive_digest, studio_and_disk_agree=True, guest_started=False)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--probe", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    require(os.name == "nt", "Windows Studio fixture")
    probe, out = args.probe.absolute(), args.out.absolute()
    for parent in (ROOT, ROOT / ".build", REPORTS, APPROOT.parent, APPROOT, APPROOT / (OWNED["base"][0] + ".app")):
        no_reparse(parent)
    require(out.parent == REPORTS and out.name.startswith("studio-manifest-owned-")
            and probe.name == "StudioLaunchProbe.exe" and probe.is_relative_to(REPORTS),
            "use new .build/reports/studio-manifest-owned-* and staged StudioLaunchProbe")
    for parent in probe.parents:
        if parent == REPORTS:
            break
        no_reparse(parent)
    no_reparse(probe)
    no_reparse(APPROOT / (OWNED["base"][0] + ".app") / OWNED["base"][0])
    out.mkdir(exist_ok=False)
    receipts = [inspect(probe, out / case[0], *case) for case in CASES]
    write_json(out / "result.json", dict(scope="owned_offscreen_studio_complete_manifest",
                                         probe_sha256=digest(probe), cases=receipts, passed=True))
    for item in receipts:
        print(f"PASS {item['format']}: Studio and disk agree on metadata, {item['files']} files, {item['directories']} directories")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
