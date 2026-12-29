"""Exercise ordinary Windows device roots whose descendants exceed MAX_PATH."""
import argparse
from contextlib import closing
import hashlib
import json
from pathlib import Path
import sqlite3
import subprocess
import sys
import uuid

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from build_native_dyld_sample import build_system_sample
from probe_apps import service_shutdown


def extended(path):
    text = str(path)
    if text.startswith("\\\\?\\"):
        return path
    if text.startswith("\\\\"):
        return Path("\\\\?\\UNC\\" + text[2:])
    return Path("\\\\?\\" + text)


def verify(args):
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    params = dict(output_dir=out / "samples")
    large = build_system_sample("NativeLargeFile", "large_file.c", **params)
    vendor = build_system_sample("NativeVendorIdentifier", "vendor_identifier.m",
                                 "-framework", "UIKit", "-framework", "Foundation", "-fobjc-arc", **params)
    save = build_system_sample("NativeAppPersistence", "app_persistence.m",
                               "-framework", "UIKit", "-framework", "Foundation", "-framework", "Security",
                               "-lobjc", "-fobjc-arc", **params)
    runner, shim, host = args.runner.resolve(), args.shim.resolve(), args.scene_host.resolve()
    data = dict(hashes={p.name: hashlib.sha256(p.read_bytes()).hexdigest() for p in
                        (runner, shim, host / "SceneHost", large / large.stem, vendor / vendor.stem, save / save.stem)},
                launches=[])

    def run(state, app, mode=None):
        stem = f"{len(data['launches']):02d}-{mode or app.stem}"
        report = out / (stem + ".json")
        cmd = [runner, *([host, "--client-app", app] if app == save else [app]),
               "--dyld-start", "--dyld-cache", args.cache.resolve(), "--device-state", state,
               "--exec-timeout-ms", "30000", "--report", report, "--mute-audio"]
        if app != large:
            cmd += ["--shim", shim]
        if app == save:
            cmd += ["--launchd-service", "com.apple.frontboard.systemappservices", "--hidden-window",
                    "--", "dev.ipaworkbench.native.nativeapppersistence"]
        if mode:
            cmd += ["--", mode]
        proc = subprocess.run(cmd, cwd=ROOT, capture_output=True, timeout=70, creationflags=subprocess.CREATE_NO_WINDOW)
        (out / (stem + ".log")).write_bytes(proc.stdout + proc.stderr)
        record = dict(case=stem, state_chars=len(str(state)), state_bytes=len(str(state).encode()), exit=proc.returncode)
        data["launches"].append(record)
        (out / "results.json").write_text(json.dumps(data, indent=2))
        assert proc.returncode == 0, (stem, proc.returncode, proc.stderr[-300:])
        result = json.loads(report.read_bytes())
        client = result["client" if app == save else "result"]
        assert client["exit_code"] == 0 and not client["fault"], stem
        if app == save:
            stop = service_shutdown(result)
            assert stop and not any(j["fault"] or j["deadline_kill"] or j["unscheduled"] for j in stop["jobs"]), stop
            record["shutdown_us"] = stop["elapsed_us"]
        assert b"application data commit failed" not in proc.stderr
        print("PASS", stem, record["state_chars"], flush=True)
        return proc.stdout.decode("utf8", errors="replace")

    # Pass normal paths to the runner. Only the host-side inspector uses
    # extended paths. No junctions or globally enabled long-path policy needed.
    edge = out / "volume boundary"
    while len(str(edge)) < 151:
        edge /= "nested-" + "a" * min(32, 151-len(str(edge)))
    run(edge, large, "write")
    dbpath, = extended(edge).rglob("volume.sqlite3")
    with closing(sqlite3.connect(dbpath)) as db:
        token, = db.execute("SELECT payload FROM nodes WHERE path='/private/var/tmp/data-file-test'").fetchone()
        payload = dbpath.parent / "files" / token
        prefix = len(str(extended(edge))) - len(str(edge))
        data.update(database_chars=len(str(dbpath))-prefix, payload_chars=len(str(payload))-prefix)
        assert data["payload_chars"] >= 260 and payload.stat().st_size == 4 * 1024**3 + 127
    assert "large file restart" in run(edge, large, "read")

    legacy = out / ("旧卷迁移 " * 12 + "A") / ("设备 目录" * 16)
    run(legacy, large, "legacy-write")
    old, = extended(legacy).rglob("volume.sqlite3")
    with closing(sqlite3.connect(old)) as db:
        for name, token in db.execute("SELECT path,payload FROM nodes WHERE payload != ''").fetchall():
            db.execute("UPDATE nodes SET bytes=? WHERE path=?", ((old.parent / "files" / token).read_bytes(), name))
        db.execute("ALTER TABLE nodes DROP COLUMN payload")
        db.commit()
    assert "legacy bytes preserved" in run(legacy, large, "legacy-read")
    backup = old.parent / "volume-before-external-files.sqlite3"
    assert backup.is_file()
    with closing(sqlite3.connect(backup)) as db:
        assert db.execute("SELECT bytes FROM nodes WHERE path='/private/var/tmp/data-file-test'").fetchone()[0] == b"old save survives\0"
    before = hashlib.sha256(backup.read_bytes()).digest()
    assert "legacy bytes preserved" in run(legacy, large, "legacy-read")
    assert hashlib.sha256(backup.read_bytes()).digest() == before

    deep = out.joinpath(*["设备资料" * 18 + str(i) for i in range(6)])
    assert len(str(deep).encode()) > 1040
    first, second = deep / "A", deep / "B"
    ids = [uuid.UUID(run(state, vendor).strip()) for state in (first, second, first)]
    assert ids[0] == ids[2] and ids[0] != ids[1] and all(i.version == 4 for i in ids)
    for state, n in [(first, 0), (first, 1), (second, 0), (first, 2)]:
        output = run(state, save)
        assert f"read defaults {n} documents {n} caches {n} keychain {n}" in output
        assert "keychain write status 0" in output
    for state in (first, second):
        for name in ("keychain.sqlite3", "device-identity.sqlite3", "vendor-identifiers.sqlite3"):
            assert (extended(state) / name).stat().st_size > 0
    data["passed"] = True
    (out / "results.json").write_text(json.dumps(data, indent=2))
    print("PASS long device paths, sparse payload, migration, backup, vendor, two isolated stores")


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    for option in ("runner", "shim", "scene-host", "out"):
        cli.add_argument("--" + option, type=Path, required=True)
    cli.add_argument("--cache", type=Path, default=ROOT / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e")
    verify(cli.parse_args())
