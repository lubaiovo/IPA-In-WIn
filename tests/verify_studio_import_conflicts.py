"""Run the real offscreen Studio import dialog against owned, well-formed packages."""
import argparse
import os
from pathlib import Path
import plistlib
import shutil
import subprocess
from zipfile import ZIP_DEFLATED, ZipFile

from verify_owned_counter_journey import ROOT, QT, REPORTS, digest, no_reparse, require, write_json

APPROOT = ROOT / ".build" / "native-tests" / "signed"
COMMON = "dev.ipaworkbench.importfixture"
TITLE = "\u540c\u540d\u793a\u4f8b"
OWNED = {
    "base": ("NativeStatev1", COMMON, "1.0", "1", "73515f455dc2aafa8612df383f3c1e8fa9f236596b3fac04511c7856e46ce81a"),
    "version": ("NativeStatev2", COMMON, "2.0", "2", "643e1175d4f27f96a36ba8ccad9a5d834d34a2c29003f2376ab97d5c5d7a594c"),
    "peer": ("NativeStatepeer", COMMON + ".peer", "2.0", "2", "7ddb76c22271d410fb3e898aecf4e7ecb25d08dc88ecfbb98b15ee9e2c68997f"),
}
MARKER = b"PASS Studio identifies mixed import conflicts without replacing an existing installation"


def make_package(path, name, bundle, version, build, pin):
    directory = APPROOT / (name + ".app")
    executable = directory / name
    no_reparse(directory)
    no_reparse(executable)
    require(digest(executable) == pin, "owned fixture binary does not match archived project evidence")
    # Only build new installation fixtures, following the project's existing
    # two-version sample layout. No existing IPA or executable is altered.
    info = dict(CFBundleIdentifier=bundle, CFBundleExecutable=name, CFBundleDisplayName=TITLE,
                CFBundleName=TITLE, CFBundleShortVersionString=version, CFBundleVersion=build,
                CFBundlePackageType="APPL", CFBundleSupportedPlatforms=["iPhoneOS"])
    prefix = "Payload/" + directory.name + "/"
    path.parent.mkdir(parents=True)
    with ZipFile(path, "x", ZIP_DEFLATED) as package:
        package.writestr(prefix + "Info.plist", plistlib.dumps(info))
        package.write(executable, prefix + name)
        package.writestr(prefix + "version.txt", version)
    return digest(path)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--probe", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    require(os.name == "nt", "Windows Studio fixture")
    probe, out = args.probe.absolute(), args.out.absolute()
    for parent in (ROOT, ROOT / ".build", REPORTS, APPROOT.parent, APPROOT):
        no_reparse(parent)
    require(out.parent == REPORTS and out.name.startswith("studio-conflicts-owned-")
            and probe.name == "StudioLaunchProbe.exe" and probe.is_relative_to(REPORTS),
            "use fresh .build/reports/studio-conflicts-owned-* and a staged StudioLaunchProbe")
    for parent in probe.parents:
        if parent == REPORTS:
            break
        no_reparse(parent)
    no_reparse(probe)

    out.mkdir(exist_ok=False)
    workspace, incoming, tmp = (out / part for part in ("library", "incoming", "tmp"))
    (workspace / "app" / "apps").mkdir(parents=True)
    (workspace / ".studio-launch-fixture").touch()
    tmp.mkdir()
    archived = {key: incoming / key / "Shared.ipa" for key in OWNED}
    recorded = {key: make_package(archive, *OWNED[key]) for key, archive in archived.items()}
    aliases = {"peer": incoming / "Peer.ipa", "version": incoming / "Upgrade.ipa"}
    for key, alias in aliases.items():
        shutil.copyfile(archived[key], alias)
        require(digest(alias) == recorded[key], "new filename changed archive content")

    env = dict(os.environ, QT_QPA_PLATFORM="offscreen", QT_PLUGIN_PATH=str(QT / "plugins"),
               PATH=str(QT / "bin") + os.pathsep + os.environ.get("PATH", ""), TEMP=str(tmp), TMP=str(tmp))
    log = out / "studio-conflicts.log"
    command = [probe, workspace, archived["base"], "--inspect-import-conflicts", archived["peer"],
               archived["version"], aliases["peer"], aliases["version"]]
    with log.open("xb") as stream:
        proc = subprocess.run([str(x) for x in command], cwd=workspace, env=env, stdout=stream,
                              stderr=subprocess.STDOUT, creationflags=subprocess.CREATE_NO_WINDOW, timeout=50)
    prefix = workspace / "app" / "installed" / "apps"
    installed = {}
    for key, slot in (("base", "Shared"), ("peer", "Peer"), ("version", "Upgrade")):
        name, _, version, _, sha = OWNED[key]
        app = prefix / slot / (name + ".app")
        existing = app / name
        installed[key] = (existing.is_file() and digest(existing) == sha and
                          (app / "version.txt").read_text(encoding="utf-8") == version)
    retain = prefix / "Shared" / "fixture-retention.txt"
    unchanged = retain.is_file() and retain.read_bytes() == b"keep installed slot\n"
    copies_ok = all(digest(path) == recorded[key] for key, path in archived.items())
    passed = (proc.returncode == 0 and MARKER in log.read_bytes() and all(installed.values())
              and unchanged and copies_ok and not (workspace / "app" / "sandboxes").exists())
    write_json(out / "result.json", dict(scope="owned_offscreen_studio_import_conflicts", passed=passed,
                                         probe_sha256=digest(probe), exit=proc.returncode, archive_sha256=recorded,
                                         installed_matches=installed, installed_slot_retained=unchanged,
                                         owned_packages_unchanged=copies_ok))
    if passed:
        print(MARKER.decode())
    else:
        print(f"import conflicts probe exit {proc.returncode}; see {log}")
    return 0 if passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
