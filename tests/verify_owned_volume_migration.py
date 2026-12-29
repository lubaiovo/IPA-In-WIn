"""Exercise the host's supported legacy-BLOB upgrade on a self-generated SQLite store.

Does not launch any app, older executable, or guest. The backup is opened
read-only with queries valid for the pre-payload schema.
"""
import argparse
from contextlib import closing
import hashlib
import json
import os
from pathlib import Path
import re
import sqlite3
import subprocess


ROOT = Path(__file__).resolve().parents[1]
REPORTS = ROOT / ".build" / "reports"
BUNDLE = "org.owned.volume.legacy"
IDENTITY = "7aea3120-e2dd-403d-8bb0-a44b6586ad91"
VOLUME = "/private/var/mobile/Containers/Data/Application/" + IDENTITY
STATE = "owned-legacy-state"
DB = "volume.sqlite3"
BACKUP = "volume-before-external-files.sqlite3"
BIG = VOLUME + "/Documents/Slots/Autosave/session.bin"
NOTES = VOLUME + "/Documents/notes.bin"
EMPTY = VOLUME + "/Documents/empty.bin"
PREFS = VOLUME + "/Library/Preferences/options.bin"


def pattern(length, seed):
    return bytes(1 + (i * 127 + i // 193 + seed) % 250 for i in range(length))


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def real(path):
    assert not path.is_symlink() and not path.is_junction(), path


def create_legacy(case, contents):
    base = case / STATE / hashlib.sha256(BUNDLE.encode("ascii")).hexdigest()
    base.mkdir(parents=True, exist_ok=False)
    with closing(sqlite3.connect(base / DB)) as db, db:
        db.executescript("""
            PRAGMA journal_mode=WAL;
            PRAGMA foreign_keys=ON;
            CREATE TABLE container(bundle TEXT PRIMARY KEY,uuid TEXT NOT NULL);
            CREATE TABLE nodes(path TEXT PRIMARY KEY,inode INTEGER UNIQUE NOT NULL,
                directory INTEGER NOT NULL,mode INTEGER NOT NULL,uid INTEGER NOT NULL,gid INTEGER NOT NULL,
                created INTEGER NOT NULL,changed INTEGER NOT NULL,mtime INTEGER NOT NULL,bytes BLOB NOT NULL);
            CREATE TABLE attrs(path TEXT REFERENCES nodes(path) ON DELETE CASCADE,
                name TEXT,value BLOB NOT NULL,PRIMARY KEY(path,name));
            CREATE TABLE birth_times(path TEXT NOT NULL PRIMARY KEY REFERENCES nodes(path) ON DELETE CASCADE,
                seconds INTEGER NOT NULL,nanoseconds INTEGER NOT NULL);
            CREATE TABLE file_times(path TEXT NOT NULL PRIMARY KEY REFERENCES nodes(path) ON DELETE CASCADE,
                access_sec INTEGER NOT NULL,access_nsec INTEGER NOT NULL,modify_sec INTEGER NOT NULL,modify_nsec INTEGER NOT NULL);
        """)
        db.execute("INSERT INTO container VALUES(?,?)", (BUNDLE, IDENTITY))
        # This old layout did not store the ancestor directory entries.
        for inode, (path, data) in enumerate(contents.items(), 70):
            db.execute("INSERT INTO nodes VALUES(?,?,?,?,?,?,?,?,?,?)",
                       (path, inode, 0, 0o600, 501, 501, 1700000000, 1700000100, 1700000200, data))
        db.execute("INSERT INTO attrs VALUES(?,?,?)", (BIG, "user.owned-label", b"own"))
        db.execute("INSERT INTO birth_times VALUES(?,?,?)", (BIG, 1700000000, 1234))
        db.execute("INSERT INTO file_times VALUES(?,?,?,?,?)", (BIG, 1700000300, 4321, 1700000400, 5555))
    return base


def legacy_contents(path, expected):
    real(path)
    with closing(sqlite3.connect(path.as_uri() + "?mode=ro", uri=True)) as db:
        assert [r[1] for r in db.execute("PRAGMA table_info(nodes)")] == [
            "path", "inode", "directory", "mode", "uid", "gid", "created", "changed", "mtime", "bytes"]
        assert db.execute("PRAGMA integrity_check").fetchone() == ("ok",)
        assert db.execute("SELECT bundle,uuid FROM container").fetchall() == [(BUNDLE, IDENTITY)]
        assert dict(db.execute("SELECT path,bytes FROM nodes")) == expected
        assert db.execute("SELECT path,name,value FROM attrs").fetchall() == [(BIG, "user.owned-label", b"own")]
        assert db.execute("SELECT path,seconds,nanoseconds FROM birth_times").fetchall() == [(BIG, 1700000000, 1234)]
        assert db.execute("SELECT * FROM file_times").fetchall() == [(BIG, 1700000300, 4321, 1700000400, 5555)]


def modern_payloads(base, expected):
    with closing(sqlite3.connect((base / DB).as_uri() + "?mode=ro", uri=True)) as db:
        assert db.execute("PRAGMA integrity_check").fetchone() == ("ok",)
        entries = db.execute("SELECT path,payload,length(bytes) FROM nodes WHERE path IN (?,?,?,?)",
                             (BIG, NOTES, EMPTY, PREFS)).fetchall()
        assert len(entries) == len(expected)
    result = {}
    for path, token, inline in entries:
        assert inline == 0 and re.fullmatch("[0-9a-f]{32}", token), (path, inline)
        candidate = base / "files" / token
        real(candidate)
        assert candidate.read_bytes() == expected[path], path
        result[path] = token
    return result


def run(probe, stage):
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith("IPA_")}
    old = {BIG: pattern(1055287, 31), NOTES: pattern(626, 73), EMPTY: b"", PREFS: pattern(73, 51)}
    new = dict(old)
    new[NOTES] = pattern(979, 167)
    all_cases = {}
    for fault in ("none", "fail-first-write", "fail-short-write", "fail-flush"):
        case = stage / fault
        case.mkdir()
        env.update(TEMP=str(case), TMP=str(case))
        base = create_legacy(case, old)
        backup = base / BACKUP
        assert not backup.exists()
        legacy_contents(base / DB, old)
        observed = []

        def launch(phase):
            result = subprocess.run([probe, "--verify-owned-volume-migration", phase],
                                    cwd=case, env=env, capture_output=True, timeout=45,
                                    creationflags=subprocess.CREATE_NO_WINDOW | subprocess.IDLE_PRIORITY_CLASS)
            with (case / (phase + ".stdout")).open("xb") as f:
                f.write(result.stdout)
            with (case / (phase + ".stderr")).open("xb") as f:
                f.write(result.stderr)
            assert result.returncode == 0 and not result.stderr, (phase, result)
            parts = result.stdout.decode("ascii").strip().split()
            assert parts[:2] == ["legacy", phase], parts
            return dict((k, int(v)) for k, v in (x.split("=") for x in parts[2:]))

        before_retry = None
        stopping = None
        if fault != "none":
            stopping = launch(fault)
            assert stopping == {"stopping_before_commit": 1, "written_prefix": 4096 if fault == "fail-short-write" else 0}
            legacy_contents(base / DB, old)
            legacy_contents(backup, old)
            before_retry = sha(backup)

        for phase, expected in (("open", old), ("edit", new), ("reopen-edited", new)):
            details = launch(phase)
            byte_total = sum(map(len, old.values())) if phase == "edit" else sum(map(len, expected.values()))
            if phase == "edit":
                byte_total += len(new[NOTES])
            assert details == {"files": 4, "regenerated_directories": 6, "compared_bytes": byte_total}, details
            upgraded_tokens = modern_payloads(base, expected)
            if not observed:
                stable_tokens = upgraded_tokens
                legacy_contents(backup, old)
                backup_hash = sha(backup)
                if before_retry:
                    assert backup_hash == before_retry
            else:
                assert upgraded_tokens == stable_tokens
                assert sha(backup) == backup_hash
            observed.append({"phase": phase, **details})
        legacy_contents(backup, old)
        assert not (base / (BACKUP + ".tmp")).exists()
        all_cases[fault] = {"interrupted": stopping, "new_sessions": observed,
                            "backup_unchanged": True, "old_schema_backup_readable": True}
        print(f"{fault}: legacy backup unchanged and four files reopened")
    return {"cases": all_cases, "source_sha256": sha(ROOT / "native/src/data_volume.cpp"),
            "probe_sha256": sha(probe),
            "scope": "Production host volume migration with an authored old-schema fixture, backup read with the old schema, and no application downgrade or guest execution."}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--probe", type=Path, required=True)
    parser.add_argument("--stage", required=True)
    args = parser.parse_args()
    if not re.fullmatch(r"owned-volume-migration-[a-z0-9-]+", args.stage):
        raise ValueError("choose a fresh dedicated project report name")
    probe = args.probe.absolute()
    for path in (ROOT, ROOT / ".build", REPORTS, probe.parent, probe):
        real(path)
    if probe.parent.parent != REPORTS or not probe.parent.name.startswith("owned-volume-") or probe.name != "owned-data-volume-win-probe.exe":
        raise ValueError("use the staged file-only project volume probe")
    stage = REPORTS / args.stage
    stage.mkdir(exist_ok=False)
    result = run(probe, stage)
    with (stage / "result.json").open("x", encoding="utf-8") as f:
        json.dump(result, f, indent=2)
    print(f"report SHA-256: {sha(stage / 'result.json')}")


if __name__ == "__main__":
    main()
