#!/usr/bin/env python3
"""Independent Windows acceptance for the project-owned ARM64 ProbeCounter IPA.

Runs the Qt offscreen legacy PlayerWindow twice, and checks import through the
current C++ Studio's dedicated inspect-import test entry. Does not run the
C++ guest runner, read user saves, or modify released binaries.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import shutil
import stat
import subprocess
import sys
from zipfile import ZipFile

ROOT = Path(__file__).resolve().parents[1]
REPORTS = ROOT / ".build" / "reports"
SOURCE = ROOT / "app" / "apps" / "ProbeCounter.ipa"
BUNDLE = "local.ipaworkbench.probecounter"
APP = "ProbeCounter.app"
PAYLOAD = "Payload/" + APP + "/"
PIN = "9491240896231e2e1348213c99936bda68f5a1e0879ebe3be8948742a502ea8e"
STUDIO = ROOT / ".build" / "studio-launch-probe" / "StudioLaunchProbe.exe"
QT = ROOT / ".build" / "native-deps" / "qt"


def require(ok, reason):
    if not ok:
        raise RuntimeError(reason)


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def read_json(path):
    return json.loads(path.read_bytes())


def write_json(path, value):
    with path.open("x", encoding="utf-8") as stream:
        json.dump(value, stream, ensure_ascii=False, indent=2)
        stream.write("\n")


def no_reparse(path):
    result = path.lstat()
    require(not stat.S_ISLNK(result.st_mode)
            and not (getattr(result, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT),
            "reparse point not permitted: " + path.name)


def owned_payload(path):
    require(digest(path) == PIN, "unexpected ProbeCounter IPA")
    with ZipFile(path) as archive:
        info = plistlib.loads(archive.read(PAYLOAD + "Info.plist"))
        require(info["CFBundleIdentifier"] == BUNDLE and info["CFBundleExecutable"] == "ProbeCounter"
                and info["CFBundleShortVersionString"] == "0.1", "unexpected owned package identity")
        return {entry.filename.removeprefix(PAYLOAD): hashlib.sha256(archive.read(entry)).hexdigest()
                for entry in archive.infolist() if entry.filename.startswith(PAYLOAD) and not entry.is_dir()}


def checked_out(arg):
    for path in (ROOT, ROOT / ".build", REPORTS):
        no_reparse(path)
    require(arg.absolute().parent == REPORTS and arg.name.startswith("owned-counter-"),
            "choose a fresh direct .build/reports/owned-counter-* output directory")
    return arg.absolute()


def worker(out, stage):
    for active in (out, out / "legacy", out / "incoming"):
        no_reparse(active)
    root = out / "legacy"
    incoming = out / "incoming" / SOURCE.name
    installed = root / "apps" / SOURCE.name
    require(os.environ.get("QT_QPA_PLATFORM") == "offscreen", "test requires offscreen Qt")
    sys.path.insert(0, str(ROOT / "src"))

    from PySide6.QtCore import QMimeData, QPoint, QPointF, Qt, QUrl
    from PySide6.QtGui import QDragEnterEvent, QDropEvent
    from PySide6.QtWidgets import QApplication
    from library import LibraryWindow
    from player import PlayerWindow
    from verify_gui import click_guest, wait_for

    app = QApplication([])
    app.setQuitOnLastWindowClosed(False)
    require(app.platformName() == "offscreen", "non-offscreen Qt platform")
    evidence = dict(stage=stage, pid=os.getpid(), package_sha256=PIN)

    if stage == "install":
        require(digest(incoming) == PIN and not (root / "apps").exists(), "legacy install must start empty")
        library = LibraryWindow(root)
        try:
            library.show()
            require(library.library.count() == 0, "unexpected initial library items")
            mime = QMimeData()
            mime.setUrls([QUrl.fromLocalFile(str(incoming))])
            enter = QDragEnterEvent(QPoint(200, 200), Qt.DropAction.CopyAction,
                                    mime, Qt.MouseButton.LeftButton, Qt.KeyboardModifier.NoModifier)
            QApplication.sendEvent(library, enter)
            require(enter.isAccepted(), "owned drag was not accepted")
            drop = QDropEvent(QPointF(200, 200), Qt.DropAction.CopyAction,
                              mime, Qt.MouseButton.LeftButton, Qt.KeyboardModifier.NoModifier)
            QApplication.sendEvent(library, drop)
            wait_for(lambda: library.library.count() == 1)
            entry = Path(library.library.item(0).data(Qt.ItemDataRole.UserRole))
            require(drop.isAccepted() and entry.samefile(installed) and digest(installed) == PIN,
                    "legacy drop did not install the pinned IPA")
            evidence.update(accepted=True, entries=1, installed=installed.relative_to(out).as_posix())
        finally:
            library.close()
    else:
        require(digest(installed) == PIN, "legacy player sees a different package")
        window = PlayerWindow(installed, root)
        try:
            window.show()
            wait_for(lambda: window.ready or window.error.isVisible(), seconds=10)
            require(window.ready and not window.report["failure"], "legacy guest did not start")
            require(window.report["execution_mode"] == "native_jit" and window.report["architecture"] == "arm64",
                    "expected the native ARM64 execution path")
            box = window.report["sandbox"]
            storage = Path(box["preferences"]).resolve()
            require(box["bundle_id"] == BUNDLE and storage.is_relative_to((root / "sandboxes").resolve()),
                    "legacy preferences not in the isolated fixture")
            prefs = storage / (BUNDLE + ".json")

            def shown():
                labels = [v["text"] for v in window.report["scene"]["views"] if isinstance(v.get("text"), str) and v["text"].isdigit()]
                require(len(labels) == 1, "expected one numeric guest label")
                return int(labels[0])

            evidence.update(initial_guest_label=shown(), container=box["uuid"],
                            preferences=prefs.relative_to(out).as_posix())
            if stage == "write":
                require(shown() == 0 and not prefs.exists(), "not a clean counter")
                click_guest(window, "+ 1")
                require(shown() == 1, "first click did not advance guest state")
                click_guest(window, "+ 1")
                require(shown() == 2 and not prefs.exists(), "second click did not advance, or it saved unexpectedly")
                click_guest(window, "Save value")
                require(read_json(prefs) == {"value": 2}, "guest did not persist 2")
                counts = window.report["guest_methods"]
                require(counts.get("increase:") == 2 and counts.get("saveValue:") == 1,
                        "unexpected guest callback counts")
                evidence.update(changed_to=[1, 2], written=2, guest_callbacks={"increase": 2, "save": 1})
            else:
                require(shown() == 2 and read_json(prefs) == {"value": 2},
                        "new player process did not read back 2")
                require(not window.report["guest_methods"].get("saveValue:"),
                        "reopen must read, not rewrite")
                evidence.update(restored=2)
        finally:
            window.close()
            require(not window.thread.isRunning(), "legacy guest worker did not close")
    app.processEvents()
    write_json(out / (stage + ".json"), evidence)


def execute(command, out, name, env):
    with (out / (name + ".log")).open("xb") as log:
        proc = subprocess.run(command, cwd=out, env=env, stdout=log, stderr=log,
                              timeout=55, creationflags=subprocess.CREATE_NO_WINDOW)
    require(proc.returncode == 0, f"{name} failed ({proc.returncode}); see {name}.log")


def studio_import(out, env, expected):
    workspace = out / "studio"
    (workspace / "app" / "apps").mkdir(parents=True)
    (workspace / ".studio-launch-fixture").touch()
    require(STUDIO.is_file() and (QT / "bin" / "Qt6Test.dll").is_file(), "local Studio import probe unavailable")
    probe_env = env | {"PATH": str(QT / "bin") + os.pathsep + env.get("PATH", ""),
                       "QT_PLUGIN_PATH": str(QT / "plugins")}
    execute([str(STUDIO), str(workspace), str(out / "incoming" / SOURCE.name), "--inspect-import"],
            out, "studio-import", probe_env)
    result = read_json(workspace / "inspection.json")
    app = workspace / "app" / "installed" / "apps" / SOURCE.stem / APP
    require(result["id"] == BUNDLE and result["version"] == "0.1"
            and app.joinpath("ProbeCounter").is_file(), "wrong C++ import")
    require(result["files"] == expected, "C++ Studio reported non-matching resource bytes")
    require(all(digest(app / name) == sha for name, sha in expected.items()),
            "C++ Studio installed a different payload")
    return dict(verified=True, payload_files=len(expected), bundle=BUNDLE, version="0.1",
                probe_sha256=digest(STUDIO), guest_started=False)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--worker", choices=("install", "write", "read"), help=argparse.SUPPRESS)
    args = parser.parse_args()
    require(os.name == "nt", "Windows offline acceptance only")
    out = checked_out(args.out)
    if args.worker:
        worker(out, args.worker)
        return

    for path in (SOURCE.parent.parent, SOURCE.parent, SOURCE):
        no_reparse(path)
    expected = owned_payload(SOURCE)
    out.mkdir(exist_ok=False)
    for name in ("incoming", "legacy", "tmp"):
        (out / name).mkdir()
    shutil.copyfile(SOURCE, out / "incoming" / SOURCE.name)
    env = dict(os.environ, QT_QPA_PLATFORM="offscreen", PYTHONUTF8="1", PYTHONDONTWRITEBYTECODE="1",
               TEMP=str(out / "tmp"), TMP=str(out / "tmp"))
    for stage in ("install", "write", "read"):
        execute([sys.executable, "-B", str(Path(__file__).resolve()), "--out", str(out), "--worker", stage],
                out, stage, env)
    installed, written, read = (read_json(out / (stage + ".json")) for stage in ("install", "write", "read"))
    require(written["pid"] != read["pid"] and written["container"] == read["container"],
            "expected separate player processes sharing only the isolated same-app container")
    legacy = dict(verified=True, library_entry=installed, after_user_input=written, reopened=read)
    write_json(out / "legacy-result.json", legacy)
    native = studio_import(out, env, expected)
    require(digest(SOURCE) == digest(out / "incoming" / SOURCE.name) == PIN, "owned source changed")
    write_json(out / "result.json", dict(scope="owned_offscreen_counter", package_sha256=PIN,
                                         legacy=legacy, cpp_studio_import=native,
                                         cpp_studio_launch_input_reopen="not_tested"))
    print("PASS legacy offscreen drop, ARM64 button input 0 -> 1 -> 2, save, and independent reopen -> 2")
    print(f"PASS current C++ Studio inspect-import: {native['payload_files']} exact payload files; no native guest launch")


if __name__ == "__main__":
    main()
