"""Compare installed paths and bytes to the original IPA, without launching user apps."""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile
import time
import zipfile

from verify_studio_launch import ROOT, build_system_sample, digest, studio_parser


def expected(ipa):
    files = {}
    dirs = set()
    # Studio and the guest interpret raw member names as UTF-8, including
    # archives that omitted bit 11. The Python default for those is CP437.
    with zipfile.ZipFile(ipa, metadata_encoding="utf-8") as z:
        for item in z.infolist():
            parts = item.filename.split("/")
            if len(parts) < 3 or parts[0] != "Payload" or not parts[1].endswith(".app"):
                continue
            name = "/".join(parts[2:])
            for i in range(2,len(parts)-1):
                dirs.add("/".join(parts[2:i+1]) + "/")
            if not item.is_dir():
                if item.external_attr >> 16 & 0o170000 == 0o120000:
                    raise ValueError("comparison needs link resolution")
                with z.open(item) as stream:
                    files[name] = hashlib.file_digest(stream, "sha256").hexdigest()
    return files, sorted(dirs)


def inspect(probe, env, work, ipa, *, reject=False):
    (work / "app/apps").mkdir(parents=True)
    (work / ".studio-launch-fixture").touch()
    start = time.monotonic()
    with (work / "inspect.log").open("xb") as log:
        proc = subprocess.run([probe, work, ipa, "--inspect-import"], cwd=work, env=env, timeout=200,
                              stdout=log, stderr=log, creationflags=subprocess.CREATE_NO_WINDOW)
    elapsed = time.monotonic() - start
    report = json.loads((work / "inspection.json").read_bytes())
    if reject:
        if proc.returncode != 2 or not report.get("errors") or list((work/"app/installed/apps").iterdir()):
            raise RuntimeError("expected an atomic rejection")
        return dict(rejected=report["errors"])
    if proc.returncode:
        raise RuntimeError(report.get("errors", "inspection failed"))
    files, dirs = expected(ipa)
    if report["files"] != files or sorted(report["directories"]) != dirs:
        raise RuntimeError("installation differs from IPA: " +
                           str(list(files.items() ^ report["files"].items())[:3]) +
                           str(list(set(dirs) ^ set(report["directories"]))[:3]))
    return dict(files=len(files), dirs=len(dirs), app=report["app"], id=report["id"],
                version=report["version"], import_and_hash_s=round(elapsed,3),
                hashes_sha256=hashlib.sha256(json.dumps(files,sort_keys=True).encode()).hexdigest())


def fixtures(args, probe, env, out):
    app = build_system_sample("NativeInstalledNames", "framework_localizations.m",
                              "-framework", "Foundation", "-framework", "CoreFoundation",
                              "-fobjc-arc", output_dir=out/"samples")
    prefix = "Payload/" + app.name + "/"
    archive = out/"名称.ipa"
    with zipfile.ZipFile(archive, "x", zipfile.ZIP_DEFLATED) as z:
        for path in [app/app.stem, app/"Info.plist"]:
            z.write(path, prefix+path.name)
        for name in ["star*20.json","star?20.json","CON","aux.bin","__ipa_resource_1","目录?/末尾.","目录?/末尾 "]:
            z.writestr(prefix+name, name.encode())
        z.writestr(prefix+"空*文件", b"")
        # Some IPA writers store UTF-8 bytes without setting the ZIP UTF-8
        # flag. Keep a fixture for this instead of depending on a real app.
        class RawName(zipfile.ZipInfo):
            def _encodeFilenameFlags(self):
                return self.filename.encode("utf8"), self.flag_bits & ~0x800
        z.writestr(RawName(prefix+"未标记的表情.png"), b"raw name")
    work = out/"valid"
    checks = dict(valid=inspect(probe, env, work, archive))
    dest = work/"app/installed/apps"/archive.stem/app.name
    run = subprocess.run([args.runner.resolve(), dest, "--dyld-cache", args.cache.resolve(),
                          "--dyld-start", "--", "installed-names"], timeout=40, capture_output=True,
                         creationflags=subprocess.CREATE_NO_WINDOW)
    (out / "guest.log").write_bytes(run.stdout+run.stderr)
    if run.returncode or b"installed names: read, mapped, enumerated and aliases hidden" not in run.stdout:
        raise RuntimeError(f"guest returned {run.returncode}, see guest.log")
    checks["guest"] = run.stdout.decode()
    for i, paths in enumerate([["../breakout"], ["./dot"], ["bad//empty"], ["drive:c"], ["foo\\bar"],
                               ["same*", "same*"], ["one.txt","ONE.txt"]]):
        bad = out/f"bad-{i}.ipa"
        with zipfile.ZipFile(bad,"x") as z:
            for path in [app/app.stem, app/"Info.plist"]:
                z.write(path, prefix+path.name)
            for name in paths:
                # On Windows the ZipInfo constructor normalizes backslashes.
                # Assign the exact member name afterwards to test the raw ZIP.
                raw = zipfile.ZipInfo()
                raw.filename = prefix + name
                z.writestr(raw, b"bad")
        checks[bad.name] = inspect(probe, env, out/f"bad-{i}", bad, reject=True)
    for i, target in enumerate(["../outside", "missing", "link"]):
        bad = out/f"link-{i}.ipa"
        with zipfile.ZipFile(bad, "x") as z:
            for path in (app/app.stem, app/"Info.plist"):
                z.write(path, prefix+path.name)
            link = zipfile.ZipInfo(prefix+"link")
            link.create_system = 3
            link.external_attr = 0o120777 << 16
            z.writestr(link, target.encode())
        checks[bad.name] = inspect(probe, env, out/f"link-{i}", bad, reject=True)
    return checks


def main():
    parser = studio_parser(__doc__)
    parser.add_argument("--cache", type=Path, default=ROOT / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e")
    parser.add_argument("--matrix", type=Path, help="compare all original packages in a probe_apps summary")
    args = parser.parse_args()
    out = args.out.resolve()
    out.mkdir(parents=True,exist_ok=False)
    probe = ROOT / ".build/studio-launch-probe/StudioLaunchProbe.exe"
    qt = args.qt.resolve()
    env = dict(os.environ, QT_QPA_PLATFORM="offscreen", QT_PLUGIN_PATH=str(qt / "plugins"),
               PATH=str(qt / "bin") + os.pathsep + os.environ["PATH"])
    report = dict(probe=digest(probe), runner=digest(args.runner), passed=False, matrix=[])
    def save():
        (out/"result.json").write_text(json.dumps(report,indent=2,ensure_ascii=False),encoding="utf8")
    save()
    try:
        report["fixtures"] = fixtures(args, probe, env, out)
        print("PASS resource names and invalid archive rejections", flush=True)
        save()
        for index, row in enumerate(json.loads(args.matrix.read_bytes()) if args.matrix else [],1):
            ipa = Path(row["input"])
            item = dict(input=str(ipa), name=row["name"], passed=False)
            report["matrix"].append(item)
            try:
                item["sha256"] = digest(ipa)
                if item["sha256"] != row["fingerprint"]["input_sha256"]:
                    raise RuntimeError("IPA differs from reference")
                # Only this newly created scratch installation is temporary.
                # No runtime, image link, existing library or device is attached.
                with tempfile.TemporaryDirectory(dir=out) as tmp:
                    work = Path(tmp)
                    try:
                        item.update(inspect(probe, env, work, ipa))
                    finally:
                        if (work / "inspection.json").is_file():
                            (out/f"inspection-{index:02}.json").write_bytes((work/"inspection.json").read_bytes())
                        if (work / "inspect.log").is_file():
                            (out/f"inspect-{index:02}.log").write_bytes((work/"inspect.log").read_bytes())
                item["passed"] = (item["id"] == row["bundle_id"] and item["version"] == row["version"]
                                  and digest(ipa) == item["sha256"])
            except Exception as exc:
                item["error"] = str(exc)
            print(index,item["name"],item["passed"],item.get("files"),item.get("error",""),flush=True)
            save()
        report["passed"] = all(r["passed"] for r in report["matrix"]) and digest(probe)==report["probe"]
    except Exception as exc:
        report["error"] = str(exc)
        raise
    finally:
        save()
    if not report["passed"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()
