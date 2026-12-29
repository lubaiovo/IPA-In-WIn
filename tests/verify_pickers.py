"""The pickers of iOS, answered with files of the PC: samples/native/pickers.m, off the screen, without a dialog.

    python tests/verify_pickers.py --runner RUNNER.exe --shim SHIM.dylib [--large 512]

verify() returns the checks as (name, passed, detail) for tests/verify_native_dyld.py. --large also hands over a file of
that many MB, which takes a while and needs three times that much of the disk.
"""
from __future__ import annotations

import argparse
import contextlib
import os
import plistlib
import re
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SAMPLE = "pickers.m"
sys.path[:0] = [str(ROOT / "scripts"), str(ROOT / "tests")]
FRAMEWORKS = ("UIKit", "WebKit", "Foundation", "CoreGraphics", "QuartzCore", "AVFoundation", "CoreMedia", "Photos", "PhotosUI", "UniformTypeIdentifiers")
WHEN = 1_600_000_000  # when the files were changed


def png(width: int, height: int, color) -> bytes:
    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress((b"\0" + bytes(color) * width) * height)) + chunk(b"IEND", b""))


def bmp(width: int, height: int, color) -> bytes:
    pixels = (bytes(color[::-1]) * width).ljust((width * 3 + 3) // 4 * 4, b"\0") * height
    return (b"BM" + struct.pack("<IHHI", 54 + len(pixels), 0, 0, 54) +
            struct.pack("<IiiHHIIiiII", 40, width, height, 1, 24, 0, len(pixels), 0, 0, 0, 0) + pixels)


def webp(width: int, height: int, color) -> bytes:
    """Lossless, five prefix codes of one symbol each (RFC 9649, 3.7.2.1.1)."""
    value = count = 0

    def put(bits, size):
        nonlocal value, count
        value |= bits << count
        count += size
    put(width - 1, 14), put(height - 1, 14), put(0, 1), put(0, 3)  # no alpha, version 0
    put(0, 3)  # no transform, no color cache, no meta codes
    for symbol in (color[1], color[0], color[2], 255):
        put(1, 1), put(0, 1), put(1, 1), put(symbol, 8)
    put(1, 1), put(0, 1), put(0, 1), put(0, 1)  # the distance code
    data = b"\x2f" + value.to_bytes((count + 7) // 8, "little")
    data += b"\0" * (len(data) & 1)
    return b"RIFF" + struct.pack("<I", 12 + len(data)) + b"WEBPVP8L" + struct.pack("<I", len(data)) + data


def fixtures(folder: Path) -> dict[str, Path]:
    from fixture_avc import movie
    folder.mkdir(parents=True, exist_ok=True)
    contents = {"中文 图片.png": png(60, 40, (16, 160, 64)), "b.BMP": bmp(50, 30, (32, 64, 224)), "c.webp": webp(40, 20, (240, 128, 16)),
                "clip.mp4": movie(), "报告.pdf": b"%PDF-1.4\n% not much\n", "x.txt": "hello 你好\n".encode()}
    for name, data in contents.items():
        (folder / name).write_bytes(data)
        os.utime(folder / name, (WHEN, WHEN))
    return {Path(name).suffix[1:].lower(): folder / name for name in contents}


def said_of(path: Path, name: str = "") -> str:
    """What describeFile in the sample prints."""
    data = path.read_bytes()
    return f"{name or path.name} {len(data)} bytes {zlib.crc32(data):08x} {WHEN}"


def web_sum(path: Path) -> str:
    total = 0
    for byte in path.read_bytes():
        total = (total * 31 + byte) & 0xffffffff
    return f"{total:x}"


def build(folder: Path) -> Path:
    from build_native_dyld_sample import build_system_sample
    return build_system_sample("NativePickers", SAMPLE, *[part for name in FRAMEWORKS for part in ("-framework", name)],
                               "-lz", "-fobjc-arc", output_dir=folder)


def build_late(folder: Path) -> Path:
    """An App that does not link the pickers, with a type of file, a package and a type without an extension of its own."""
    from build_native_dyld_sample import build_system_sample
    app = build_system_sample("NativePickersLate", "pickers_late.m", "-framework", "UIKit", "-framework", "Foundation", "-fobjc-arc", output_dir=folder)
    info = plistlib.loads((app / "Info.plist").read_bytes())
    info["UTExportedTypeDeclarations"] = [
        {"UTTypeIdentifier": "dev.ipaworkbench.note", "UTTypeConformsTo": ["public.data"], "UTTypeTagSpecification": {"public.filename-extension": ["Note"]}},
        {"UTTypeIdentifier": "dev.ipaworkbench.bundle", "UTTypeConformsTo": "com.apple.package", "UTTypeTagSpecification": {"public.filename-extension": "nbundle"}}]
    (app / "Info.plist").write_bytes(plistlib.dumps(info))
    return app


def run(app: Path, folder: Path, steps, answers, *, runner, shim, cache, scene_host, timeout=90, host_cache=None):
    command = [runner, scene_host, "--client-app", app, "--dyld-cache", cache, "--dyld-start",
               "--launchd-service", "com.apple.frontboard.systemappservices", "--device-state", folder / "device",
               "--shim", shim, "--hidden-window", "--mute-audio", "--exec-timeout-ms", timeout * 1000,
               "--diag-env", "PICK=" + ",".join(steps)]
    if host_cache:
        command += ["--fast-faults", "--host-cache", host_cache]
    for answer in answers:
        command += ["--picker-files", ";".join(str(path) for path in answer)]
    command += ["--", "dev.ipaworkbench.native." + app.stem.lower()]
    done = subprocess.run([str(part) for part in command], capture_output=True, timeout=timeout + 60,
                          creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    return done.returncode, done.stdout.decode("utf8", "replace").replace("\r\n", "\n"), done.stderr.decode("utf8", "replace").replace("\r\n", "\n")


def section(text: str, step: str) -> str:
    """The lines of a step: its answer and the indented ones below."""
    found = re.search(rf"^{re.escape(step)}: .*\n(?:  .*\n)*", text, re.M)
    return found.group(0) if found else ""


def verify(folder: Path, *, large: int = 0, **runtime) -> list[tuple[str, bool, object]]:
    app, files = build(folder), fixtures(folder / "chosen")
    before = {path: path.read_bytes() for path in files.values()}
    saved = folder / "saved"
    saved.mkdir()
    (saved / "成绩 1.txt").write_text("already there", "utf8")
    (saved / "busy.txt").write_text("open elsewhere", "utf8")
    checks: list[tuple[str, bool, object]] = []

    def check(name, wanted, text, log=""):
        missing = [item for item in wanted if item not in text]
        checks.append((name, not missing, {"missing": missing, "said": text[-1500:], "log": log} if missing else len(wanted)))

    # Each step with what the user chooses; None: a request that the PC does not do, which takes no answer.
    image, bitmap, web, clip, document, text = (files[kind] for kind in ("png", "bmp", "webp", "mp4", "pdf", "txt"))
    plan = [("photo", [image]), ("photos", [image, bitmap, web]), ("photo-two", [image, bitmap, web]), ("photo-video", [image, clip]),
            ("photo-any", [clip]), ("photo-screenshot", []), ("photo-live", None),
            ("image", [image]), ("image-saved", []), ("image-edit", [image]), ("image-video", [clip]), ("camera", None),
            ("file", [text]), ("files", [document, text]), ("file-pdf", [text]), ("file-text", [web]), ("file-place", [text]), ("file-folder", []),
            ("save", [saved]), ("saves", [saved]), ("save-move", [saved / "moved.txt"]),
            ("save-move-busy", [saved / "busy.txt"]), ("library", None),
            ("withdraw", None)]  # last: this one may ask before it is taken away again
    with (saved / "busy.txt").open("rb"):  # as a word processor holds it: Windows does not replace it
        code, out, log = run(app, folder, [step for step, _ in plan], [answer for _, answer in plan if answer is not None], **runtime)
    notes = [line for line in log.splitlines() if line.startswith("[picker]")]
    checks.append(("pickers: every step answers", code == 0 and "pickers done" in out,
                   {"code": code, "said": out[-3000:], "log": notes[-20:], "end": log[-1500:]} if code or "pickers done" not in out else len(plan)))
    part = {step: section(out, step) for step, _ in plan}

    def as_photo(path, image_size=None):
        stem, data = path.stem, path.read_bytes()
        # NSItemProvider names the file by the title of the picture and the usual extension of its type.
        lines = [f"  file {said_of(path, stem + path.suffix.lower())}", f"  data {stem} {len(data)} bytes {zlib.crc32(data):08x}"]
        return lines + ([f"  object {stem} {image_size}"] if image_size else [])
    check("PHPicker: one picture", ["photo: 1 results", "  中文 图片 [public.png] image=1 movie=0", *as_photo(image, "60x40 10a040")], part["photo"], notes)
    check("PHPicker: several, webp and bmp", ["photos: 3 results", *as_photo(image, "60x40 10a040"), "  b [com.microsoft.bmp]", *as_photo(bitmap, "50x30 2040e0"),
                                              "  c [org.webmproject.webp]", *as_photo(web, "40x20 f08010")], part["photos"], notes)
    check("PHPicker: selectionLimit", ["photo-two: 2 results"], part["photo-two"], notes)
    check("PHPicker: videos only", ["photo-video: 1 results", "  clip [public.mpeg-4] image=0 movie=1", *as_photo(clip), "no UIImage from clip"], part["photo-video"], notes)
    check("PHPicker: no filter", ["photo-any: 1 results", "  clip [public.mpeg-4]"], part["photo-any"], notes)
    check("PHPicker: cancelled", ["photo-screenshot: 0 results"], part["photo-screenshot"], notes)
    check("PHPicker: no Live Photos on a PC", ["photo-live: 0 results"], part["photo-live"], notes)
    check("UIImagePicker: picture", ["image: public.image [UIImagePickerControllerImageURL UIImagePickerControllerMediaType UIImagePickerControllerOriginalImage]",
                                     "  original 60x40 10a040", f"  file {said_of(image)}"], part["image"], notes)
    check("UIImagePicker: cancelled", ["image-saved: cancelled"], part["image-saved"], notes)
    check("UIImagePicker: edited", ["  original 60x40 10a040", "  edited 40x40 10a040"], part["image-edit"], notes)
    check("UIImagePicker: video", ["image-video: public.movie [UIImagePickerControllerMediaType UIImagePickerControllerMediaURL]", f"  video {said_of(clip)}, "],
          part["image-video"], notes)
    check("UIImagePicker: no camera", ["camera 0"], out)
    check("documents: one", ["file: 1 files", said_of(text)], part["file"], notes)
    check("documents: several", ["files: 2 files", said_of(document), said_of(text)], part["files"], notes)
    check("documents: types", ["file-pdf: cancelled"], part["file-pdf"], notes)
    check("documents: types below the ones asked for", ["file-text: 1 files", said_of(web)], part["file-text"], notes)
    check("documents: in place", [f"  scoped=1 {said_of(text)}"], part["file-place"], notes)
    check("documents: folder cancelled", ["file-folder: cancelled"], part["file-folder"], notes)
    check("documents: export", ["save: 1 files", "  source left=1"], part["save"], notes)
    check("documents: move", ["save-move: 1 files", "  source left=0"], part["save-move"], notes)
    check("documents: a move that fails leaves the file with the App", ["save-move-busy: cancelled", "  source left=1"], part["save-move-busy"], notes)
    found = {path.name: path.read_text("utf8") for path in saved.iterdir()}
    wanted = {"成绩 1.txt": "already there", "成绩 1 (2).txt": "第一个文件", "成绩 1 (3).txt": "第一个文件", "two_ b.txt": "second", "moved.txt": "第一个文件", "busy.txt": "open elsewhere"}
    checks.append(("documents: exported files on the PC", found == wanted, found if found != wanted else len(found)))
    check("photo library: an answer", ["library answers ", "library holds 0"], out, notes)
    check("pickers: what the PC does not do is noted", ["[picker] unsupported, answered as cancelled: PHPickerFilter", "[picker] the App asks for folders",
                                                        "[picker] unsupported, opened as a copy: UIDocument", "[picker] a file cannot be saved: Windows error 5",
                                                        "[picker] refused, over the limit: c.webp", "[picker] refused, not of a kind that the App accepts: x.txt"], "\n".join(notes))

    code, out, log = run(app, folder, ["web-image", "web", "web-pdf"], [[image, web], [text], [document]], **runtime)
    notes = [line for line in log.splitlines() if line.startswith("[picker]")]
    check("web page: pictures", ["web-image: page got 2", f"  {image.name} image/png {image.stat().st_size} {web_sum(image)} 60x40",
                                 f"  {web.name} image/webp {web.stat().st_size} {web_sum(web)} 40x20"], section(out, "web-image"), notes)
    check("web page: any file", ["web: page got 1", f"  x.txt text/plain {text.stat().st_size} {web_sum(text)}"], section(out, "web"), notes)
    check("web page: accept", ["web-pdf: page got 1", f"  {document.name} application/pdf {document.stat().st_size} {web_sum(document)}"], section(out, "web-pdf"), notes)
    note = folder / "chosen/a.NOTE"
    note.write_text("a note", "utf8")
    code, out, log = run(build_late(folder), folder, [], [[text, note], [text], [image]], **runtime)
    notes = [line for line in log.splitlines() if line.startswith("[picker]")]
    check("pickers: frameworks that come late", ["at first: photos=0", "a framework with classes: 1", "5: 1 photos", "late pickers done"], out, notes + [log[-1500:]])
    check("documents: the App's own types", ["2: a.NOTE", "3: cancelled", "4: x.txt"], out, notes)
    check("documents: the App's own types, on the PC", ["limit 1, 1 extensions: note", "limit 1, 0 extensions"], "\n".join(notes))
    checks.append(("pickers: the files of the PC are unchanged", all(path.read_bytes() == data for path, data in before.items()), len(before)))

    if large:
        big = folder / "chosen/大文件.bin"
        block, sum_ = os.urandom(1 << 20), 0
        with big.open("wb") as file:
            for _ in range(large):
                file.write(block)
                sum_ = zlib.crc32(block, sum_)
        os.utime(big, (WHEN, WHEN))
        code, out, log = run(app, folder, ["file"], [[big]], timeout=300, **runtime)
        big.unlink()
        used = re.search(r"footprint (\d+) MB", out)
        passed = f"大文件.bin {large << 20} bytes {sum_:08x}" in out and used and int(used[1]) < 200
        checks.append((f"documents: {large} MB", bool(passed), out[-600:]))
    return checks


def main() -> int:
    from build_scene_host import build as build_scene_host
    with contextlib.suppress(AttributeError):
        sys.stdout.reconfigure(encoding="utf8")
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--runner", type=Path, required=True)
    parser.add_argument("--shim", type=Path, required=True)
    parser.add_argument("--cache", type=Path, default=ROOT / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e")
    parser.add_argument("--scene-host", type=Path, help="a SceneHost.app that is built already")
    parser.add_argument("--large", type=int, default=0)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="ipa-pickers-", ignore_cleanup_errors=True) as directory:
        folder = Path(directory)
        host = args.scene_host or build_scene_host(folder / "SceneHost.app")
        checks = verify(folder, large=args.large, runner=args.runner.resolve(), shim=args.shim.resolve(), cache=args.cache, scene_host=host)
    for name, passed, detail in checks:
        print("PASS" if passed else "FAIL", name, "" if passed else detail)
    return 0 if all(passed for _, passed, _ in checks) else 1


if __name__ == "__main__":
    raise SystemExit(main())
