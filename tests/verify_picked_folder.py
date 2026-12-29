"""Drive UTTypeFolder through the same --picker-files answers as verify_pickers.py."""
import argparse
import os
from pathlib import Path
import tempfile

from verify_pickers import ROOT, run


def build(folder):
    from build_native_dyld_sample import build_system_sample
    return build_system_sample("NativePickedFolder", "picked_folder.m", "-framework", "UIKit", "-framework", "Foundation",
                               "-framework", "UniformTypeIdentifiers", "-fobjc-arc", output_dir=folder)


def verify(app, work, **runtime):
    import _winapi

    picked = work / "选择"
    (picked / "nested").mkdir(parents=True)
    (picked / "nested/input.txt").write_bytes(b"input")
    (picked / "源.txt").write_bytes(b"source")
    (picked / "delete.txt").write_bytes(b"obsolete")
    private = work / "private.txt"
    private.write_bytes(b"private")
    os.link(private, picked / "linked.txt")
    outside = work / "outside"
    outside.mkdir()
    (outside / "private.txt").write_bytes(b"outside")
    _winapi.CreateJunction(str(outside), str(picked / "jump"))

    def phase(step, answers, expected):
        code, out, log = run(app, work, [step], answers, **runtime)
        if code or not all(item in out for item in expected):
            raise AssertionError(f"{step} exit {code}\n{out[-1800:]}\n{log[-3500:]}")
        print("PASS", step, ", ".join(expected), flush=True)

    phase("pick", [[picked], []], ["folder picked", "directory read", "names checked", "vnode write", "coordinated",
                                   "renamed and deleted", "presenter notified", "replacement notified",
                                   "bookmark saved and scope stopped", "folder cancelled"])
    assert private.read_bytes() == b"private" and (outside / "private.txt").read_bytes() == b"outside"
    assert (picked / "nested/input.txt").read_bytes() == b"input"
    assert (picked / "result.txt").read_bytes() == b"replaced"
    assert not (picked / "first").exists() and not (picked / "delete.txt").exists()
    part = "a" * 130
    assert (Path("\\\\?\\" + str(picked)) / part / part / "end").read_bytes() == b"long"
    (picked / "result.txt").write_bytes(b"changed")
    phase("restore", [], ["bookmark restored"])
    assert (picked / "result.txt").read_bytes() == b"again"
    picked.rename(work / "moved")
    phase("gone", [], ["missing folder refused"])
    print("PASS original path missing", flush=True)
    picked.mkdir()  # Same name, different directory. A bookmark must not authorize it.
    phase("gone", [], ["missing folder refused"])
    assert not list(picked.iterdir())
    print("PASS replacement directory refused", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for flag in ("runner", "shim", "scene-host", "cache"):
        parser.add_argument("--" + flag, type=Path, required=True)
    parser.add_argument("--app", type=Path, help="use an already built NativePickedFolder.app")
    parser.add_argument("--host-cache", type=Path, default=ROOT / ".build/picked-folder-cache")
    args = vars(parser.parse_args())
    # Cleanup also has to reach the >MAX_PATH fixture on older Windows installations.
    prefix = "\\\\?\\"
    with tempfile.TemporaryDirectory(dir=prefix + str(ROOT / ".build"), prefix="folder-test-") as directory:
        work = Path(directory.removeprefix(prefix))
        verify(args.pop("app") or build(work), work, **args)
