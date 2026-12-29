"""The photo library of an App and its folder on the PC: samples/native/photo_folder.m, off the screen.

    python tests/verify_photos.py --runner RUNNER.exe --shim SHIM.dylib --scene-host SceneHost.app

verify() returns the checks as (name, passed, detail) for tests/verify_native_dyld.py.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path[:0] = [str(ROOT / "scripts"), str(ROOT / "tests")]
from verify_pickers import bmp, png, webp  # noqa: E402

FRAMEWORKS = ("Photos", "UIKit", "Foundation", "AVFoundation", "CoreGraphics")
WHEN = 1_600_000_000  # 2020-09-13 12:26:40, when the files were changed
NAME = "NativePhotoFolder"


def dated_png(width: int, height: int, color, date: str) -> bytes:
    """With an eXIf chunk that says when it was taken."""
    import zlib
    text = date.encode() + b"\0"
    # Big-endian TIFF: IFD0 with ExifIFD at 26, that one with DateTimeOriginal at 44.
    exif = (b"MM\0*" + struct.pack(">I", 8) + struct.pack(">HHHII", 1, 0x8769, 4, 1, 26) + struct.pack(">I", 0) +
            struct.pack(">HHHII", 1, 0x9003, 2, len(text), 44) + struct.pack(">I", 0) + text)
    data = png(width, height, color)
    chunk = struct.pack(">I", len(exif)) + b"eXIf" + exif + struct.pack(">I", zlib.crc32(b"eXIf" + exif))
    return data[:33] + chunk + data[33:]


def put(path: Path, data: bytes, when: int = WHEN) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)
    os.utime(path, (when, when))


def digest(data: bytes) -> str:
    return f"read {len(data)} {hashlib.sha256(data).hexdigest()[:8]}"


def build(folder: Path) -> Path:
    from build_native_dyld_sample import build_system_sample, entitle
    from fixture_avc import movie
    app = build_system_sample(NAME, "photo_folder.m", *[part for name in FRAMEWORKS for part in ("-framework", name)], "-fobjc-arc", output_dir=folder)
    (app / "app.mp4").write_bytes(movie())
    return entitle(app, "dev.ipaworkbench.native." + NAME.lower())


def near(line: str, size: tuple[int, int], color: tuple[int, int, int]) -> bool:
    """The size and the color of a picture that the sample has drawn. They go through a JPEG."""
    found = re.search(r" (\d+)x(\d+) ([0-9a-f]{6})$", line.rstrip())
    return bool(found) and (int(found[1]), int(found[2])) == size and all(abs(a - b) <= 6 for a, b in zip(bytes.fromhex(found[3]), color))


class App:
    """One run. `act` maps a line of the sample to what happens on the PC when it is printed."""

    def __init__(self, app: Path, device: Path, steps: str, options=(), act=None, *, runner, shim, cache, scene_host, timeout=120):
        command = [runner, scene_host, "--client-app", app, "--dyld-cache", cache, "--dyld-start",
                   "--launchd-service", "com.apple.frontboard.systemappservices", "--device-state", device,
                   "--shim", shim, "--hidden-window", "--mute-audio", "--exec-timeout-ms", timeout * 1000, *options,
                   "--diag-env", "PHOTO_STEPS=" + steps, "--", "dev.ipaworkbench.native." + app.stem.lower()]
        began = time.monotonic()
        process = subprocess.Popen([str(part) for part in command], stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                   creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        log: list[bytes] = []
        App.running = process
        reader = threading.Thread(target=lambda: log.append(process.stderr.read()))
        reader.start()
        lines = []
        act = dict(act or {})
        for raw in process.stdout:
            line = raw.decode("utf8", "replace").rstrip("\r\n")
            lines.append(line)
            if line in act:
                act.pop(line)()
        self.code = process.wait(timeout + 60)
        reader.join()
        self.seconds = time.monotonic() - began
        self.out, self.log = "\n".join(lines) + "\n", log[0].decode("utf8", "replace").replace("\r\n", "\n")
        self.ended = self.code == 0 and "steps done" in self.out and not act
        self.compared = "[photos] from the folder " in self.log  # it has looked through the folder; before that nothing changes

    @property
    def told(self) -> str:
        """For a check that fails."""
        lines = [line for line in self.log.splitlines() if line.startswith(("[photos]", "[alert]"))]
        return "\n".join([f"exit code {self.code}, {self.seconds:.1f} s", self.out, *lines, "...", self.log[-1500:]])

    def step(self, name: str, nth: int = 0) -> str:
        """The lines of a step. Services of iOS print too, most of them when the App has ended."""
        parts = re.split(r"^> (.*)\n", self.out.split("steps done\n")[0], flags=re.M)[1:]
        found = [body for title, body in zip(parts[::2], parts[1::2]) if title == name]
        return found[nth] if nth < len(found) else ""


class denied:
    """What this user may not do with a folder, until the end of the block. S-1-1-0 is everyone."""

    def __init__(self, path: Path, rights: str):
        self.path, self.rights = path, rights

    def __enter__(self):
        subprocess.run(["icacls", str(self.path), "/deny", f"*S-1-1-0:({self.rights})"], check=True, capture_output=True)

    def __exit__(self, *_):
        subprocess.run(["icacls", str(self.path), "/remove:d", "*S-1-1-0"], check=True, capture_output=True)


class exclusive:
    """A file that nobody else can open, until close()."""

    def __init__(self, path: Path):
        import ctypes
        self.kernel = ctypes.WinDLL("kernel32")
        self.kernel.CreateFileW.restype = ctypes.c_void_p
        self.handle = self.kernel.CreateFileW(ctypes.c_wchar_p(str(path)), 0x80000000, 0, None, 3, 0, None)
        assert self.handle != ctypes.c_void_p(-1).value

    def close(self) -> None:
        if self.handle:
            import ctypes
            self.kernel.CloseHandle(ctypes.c_void_p(self.handle))
            self.handle = None


def verify(folder: Path, **runtime) -> list[tuple[str, bool, object]]:
    from fixture_avc import movie
    app, checks = build(folder), []
    photos, device = folder / "照片", folder / "device"
    answers = device / "photo-access.json"

    def check(name, passed, detail=""):
        checks.append((name, bool(passed), detail))

    def names(text: str) -> list[str]:
        return re.findall(r"^  (.*?) \| ", text, re.M)

    def run(steps, *options, act=None, where=device, pictures=photos, access="ask"):
        given = ["--photos", pictures, "--photo-access", access] if access else []
        return App(app, where, steps, [*given, *options], act, **runtime)

    # Without the options: as before there was a library.
    one = run("status,ask,ask-add,list", access=None, where=folder / "device-none")
    check("photos: none without the option", one.ended and "status 2, adding 2" in one.out and "asked 2" in one.out and "library 0" in one.out and
          "assetsd" not in one.log, one.told)

    put(photos / "日期.png", dated_png(64, 48, (200, 40, 40), "2019:02:03 04:05:06"))
    put(photos / "旅行/海边.webp", webp(40, 20, (240, 128, 16)), WHEN + 60)
    put(photos / "旅行/b.BMP", bmp(50, 30, (32, 64, 224)), WHEN + 120)
    put(photos / "clip.mp4", movie(), WHEN + 180)
    put(photos / "坏的.jpg", b"not a picture")
    put(photos / "notes.txt", b"text")

    # Not allowed.
    media = "peek:/var/mobile/Media"
    one = run(f"peek,status,ask,status,list,ask,peek,{media}", "--alert-answers", "1")
    check("photos: no way around the answer", one.step("peek") == one.step("peek", 1) == one.step(media) == "peek: Operation not permitted\n", one.out)
    check("photos: not allowed", one.ended and "status 0, adding 0" in one.step("status") and "asked 2" in one.step("ask") and
          "status 2" in one.step("status", 1) and "library 0" in one.out, one.told)
    check("photos: asked once", one.log.count("[alert] nobody is asked") == 1 and "asked 2" in one.step("ask", 1), one.log[-2000:])
    check("photos: the answer is remembered", answers.is_file() and json.loads(answers.read_text("utf8")) == {"dev.ipaworkbench.native.nativephotofolder": "deny"},
          answers.is_file() and answers.read_text("utf8"))
    one = run("status,ask")
    check("photos: not asked again", one.ended and "status 2" in one.out and "asked 2" in one.out and "[alert]" not in one.log, one.told)
    if answers.is_file():
        answers.unlink()
    one = run("status,ask,status")
    check("photos: nobody answers", one.ended and "asked 2" in one.out and not answers.is_file(), one.told)

    # Allowed: what is in the folder is there when the App goes on.
    one = run(f"ask,list,ids,read:海边.webp,status,peek,{media}/PhotoFolder,thumb:日期.png,image:海边.webp", "--alert-answers", "0")
    listed = one.step("list")
    check("photos: allowed", one.ended and "asked 3" in one.out and "status 3, adding 3" in one.out, one.told)
    check("photos: the folder is there at once", names(listed) == ["b.BMP", "clip.mp4", "日期.png", "海边.webp"], listed)
    check("photos: sizes, kinds and dates", all(line in listed for line in (
        "  b.BMP | 1 | 50x30 | 0.0 | 2020-09-13 12:28:40", "  日期.png | 1 | 64x48 | 0.0 | ", "  海边.webp | 1 | 40x20 | 0.0 | 2020-09-13 12:27:40")) and
        re.search(r"^  clip\.mp4 \| 2 \| ", listed, re.M), listed)
    check("photos: the original bytes", digest((photos / "旅行/海边.webp").read_bytes()) in one.out, one.out)
    check("photos: an App can show them", one.step("peek") == "peek: open\n" and near(one.step("thumb:日期.png"), (64, 48), (200, 40, 40)) and
          near(one.step("image:海边.webp"), (40, 20), (240, 128, 16)), one.out)
    check("photos: what is written down about it is not for the App", one.step(media + "/PhotoFolder") == "peek: Operation not permitted\n", one.out)
    check("photos: a broken picture stays out", "a .jpg is no picture that iOS can read" in one.log, one.log[-3000:])
    first = dict(line.split(" ", 2)[1:][::-1] for line in one.step("ids").splitlines())

    # While the App runs.
    def rename():
        (photos / "旅行/b.BMP").rename(photos / "改名.BMP")

    def replace():
        put(photos / "日期.png", png(80, 60, (10, 20, 30)), WHEN + 240)

    one = run("status,list,count:5,ids,wait:3,ids,count:4,wait:4,list", act={
        "> count:5": lambda: put(photos / "新的.png", png(30, 30, (1, 2, 3)), WHEN + 300),
        "> wait:3": rename, "> count:4": lambda: (photos / "clip.mp4").unlink(), "> wait:4": replace})
    check("photos: the second run", one.ended and "status 3" in one.out and "[alert]" not in one.log and names(one.step("list")) == names(listed), one.told)
    check("photos: a new file comes in", "新的.png" in names(one.step("count:5")) and len(names(one.step("count:5"))) == 5, one.step("count:5"))
    ids = dict(line.split(" ", 2)[1:][::-1] for line in one.step("ids", 1).splitlines())
    check("photos: a file with another name is the same picture", ids.get("b.BMP") == first.get("b.BMP") and len(ids) == 5, one.step("ids", 1))
    check("photos: a file that is gone leaves", "stay in the library" not in one.log and names(one.step("count:4")) == ["b.BMP", "新的.png", "日期.png", "海边.webp"], one.step("count:4"))
    check("photos: a file with other content", "  日期.png | 1 | 80x60 | " in one.step("list", 1) and len(names(one.step("list", 1))) == 4, one.step("list", 1))

    # What the App saves and deletes.
    before = {path.name for path in photos.iterdir()}
    one = run("status,save,save-video:app.mp4,wait:5,list,delete:海边.webp,list,delete:新的.png,list", "--alert-answers", "10")
    new = sorted(path for path in photos.iterdir() if path.name not in before)
    check("photos: what the App saves appears in the folder", one.ended and "save: done" in one.out and "save-video: done" in one.out and
          len(new) == 2 and sorted(path.suffix.lower() for path in new) == [".jpg", ".mp4"] and
          next(path for path in new if path.suffix.lower() == ".mp4").read_bytes() == movie(), [str(path) for path in new] + [one.told])
    check("photos: the user keeps a picture", "delete: PHPhotosErrorDomain 3072" in one.step("delete:海边.webp") and "海边.webp" in names(one.step("list", 1)),
          one.out)
    check("photos: the user lets it go", "delete: done" in one.step("delete:新的.png") and "新的.png" not in names(one.step("list", 2)), one.out)
    check("photos: the file on the PC stays", (photos / "新的.png").is_file(), [path.name for path in photos.iterdir()])
    kept = names(one.step("list", 2))
    one = run("status,list,wait:8,list")
    check("photos: neither twice nor back again", one.ended and one.compared and names(one.step("list", 1)) == kept and len(kept) == 5 and
          {path.name for path in photos.iterdir()} == before | {path.name for path in new}, [kept, one.told])

    # Saved right before the end: the next run brings it over.
    count = len(list(photos.iterdir()))
    one = run("status,list,save")
    late = run("status,list,wait:5")
    check("photos: saved at the last moment", one.ended and late.ended and len(list(photos.iterdir())) == count + 1, [one.log[-1500:], late.log[-1500:]])

    # Files that look different and are the same, or look gone and are there.
    os.utime(photos / "日期.png", (WHEN + 240 - 3600,) * 2)  # a drive with FAT, after the clocks have changed
    os.utime(photos / "改名.BMP", (WHEN + 77,) * 2)
    subprocess.run(["attrib", "+H", str(photos / "旅行" / "海边.webp")], check=True)
    before = {path.name for path in photos.iterdir()}
    one = run("status,ids,wait:8,ids")
    subprocess.run(["attrib", "-H", str(photos / "旅行" / "海边.webp")], check=True)
    check("photos: other dates and attributes change nothing", one.ended and one.compared and one.step("ids") and one.step("ids") == one.step("ids", 1) and
          "taken away 0" in one.log and {path.name for path in photos.iterdir()} == before, one.told)

    # Somebody else has a file open and closes it, without writing.
    put(photos / "占用.png", png(20, 20, (9, 9, 9)), WHEN + 400)
    held = exclusive(photos / "占用.png")
    count = len(names(one.step("list"))) or len(one.step("ids").splitlines())
    one = run(f"status,list,wait:8,list,count:{count + 1}", act={f"> count:{count + 1}": held.close})
    held.close()
    check("photos: a file that was in use", one.ended and one.compared and "占用.png" not in names(one.step("list", 1)) and "占用.png" in names(one.step(f"count:{count + 1}")),
          one.told)

    # A folder that cannot be written now, and one in it that cannot be read.
    before, count = {path.name for path in photos.iterdir()}, count + 1
    with denied(photos, "WD,AD"), denied(photos / "旅行", "RD"):
        one = run("status,list,wait:8,save,wait:6,list")
    check("photos: a folder that cannot be written", one.ended and one.log.count("cannot be written to the PC: -13") == 1 and
          len(names(one.step("list", 1))) == count + 1 and {path.name for path in photos.iterdir()} == before, one.told)
    check("photos: one in it that cannot be read", "海边.webp" in names(one.step("list", 1)) and "taken away 0" in one.log, one.told)
    one = run("status,list,wait:8")
    check("photos: written the next time", one.ended and len(list(photos.iterdir())) == len(before) + 1, one.told)

    # Names that an App may give.
    before = {path.name for path in photos.iterdir()}
    count += 1 + 4  # what was saved, and these
    one = run("status,save-as:tool.exe,save-as:plain,save-as:CON .png,save-as:a/b:c.png,wait:6,list")
    new = {path.name for path in photos.iterdir()} - before
    check("photos: only pictures get into the folder", one.ended and new == {"tool.exe.png", "plain.png", "_CON .png", "a_b_c.png"} and
          len(names(one.step("list"))) == count, [sorted(new), one.told])

    # One that the App has saved gets other content on the PC.
    put(photos / "plain.png", png(21, 22, (7, 8, 9)), WHEN + 500)
    one = run("status,list,wait:8,list")
    check("photos: other content for what the App has saved", one.ended and one.compared and len(names(one.step("list"))) == len(names(one.step("list", 1))) == count and
          "  plain.png | 1 | 21x22 | " in one.step("list", 1) and "from the folder 1, to the folder 0, taken away 1" in one.log, one.told)

    # The same name in other letters, which Windows finds by the old one too.
    (photos / "plain.png").rename(photos / "PLAIN.png")
    one = run("status,ids,wait:8,ids")
    check("photos: a name in other letters", one.ended and one.compared and one.step("ids") == one.step("ids", 1) and
          "from the folder 0, to the folder 0, taken away 0" in one.log, one.told)
    (photos / "PLAIN.png").rename(photos / "plain.png")

    # The folder is not there, for example on a drive that is not connected.
    away = folder / "away"
    photos.rename(away)
    photos.write_bytes(b"")  # so that it is not made again
    one = run("status,list,wait:8,list")
    photos.unlink()
    away.rename(photos)
    everything = names(one.step("list", 1))
    check("photos: a folder that is away takes nothing with it", one.ended and "[photos] the folder cannot be read" in one.log and len(everything) == count, one.told)

    # Another folder at the same path, and back.
    photos.rename(away)
    one = run("status,ids,wait:8,ids")
    check("photos: a new folder at that place takes nothing away", one.ended and one.compared and one.step("ids") == one.step("ids", 1) and
          len(one.step("ids").splitlines()) == count and photos.is_dir() and not list(photos.iterdir()), one.told)
    kept_ids = one.step("ids")
    photos.rmdir()
    away.rename(photos)
    one = run("status,list,wait:8,ids")
    check("photos: the first folder again", one.ended and one.compared and one.step("ids") == kept_ids, one.told)
    photos.rename(folder / "moved")
    one = run("status,list,wait:8,ids", pictures=folder / "moved")
    (folder / "moved").rename(photos)
    check("photos: the folder at another place", one.ended and one.compared and one.step("ids") == kept_ids and "taken away 0" in one.log, one.told)

    # The user chooses another one: first a copy of it, then one with other pictures.
    copied, another = folder / "copy", folder / "another"
    shutil.copytree(photos, copied)
    one = run("status,list,wait:8,ids", pictures=copied)
    check("photos: a copy of the folder is the same", one.ended and one.compared and one.step("ids") == kept_ids, one.told)
    put(another / "其他.png", png(12, 12, (5, 5, 5)))
    one = run("status,list,wait:8,list", pictures=another)
    left = names(one.step("list", 1))
    check("photos: another folder", one.ended and one.compared and "其他.png" in left and "日期.png" not in left and "tool.exe" in left and
          [path.name for path in another.iterdir()] == ["其他.png"], [left, one.told])
    one = run("status,list,wait:8,list", pictures=copied)
    check("photos: and back to the first", one.ended and one.compared and
          # It comes in again, by the name that its file has now.
          sorted(names(one.step("list", 1))) == sorted("改名.BMP" if name == "b.BMP" else name for name in everything), [names(one.step("list", 1)), everything, one.log[-3000:]])

    # Stopped in the middle, twice: nothing is there two times, and nothing is missing.
    many, device_many = folder / "many", folder / "device-many"
    for number in range(40):
        put(many / f"{number}.png", png(16, 16 + number, (number, 0, 0)), WHEN + number)
    for seconds in (4, 6):
        run("list,wait:30", where=device_many, pictures=many, access="allow", act={
            "> wait:30": lambda: (time.sleep(seconds), App.running.kill())})
    one = run("list,count:40,wait:3,list", where=device_many, pictures=many, access="allow")
    check("photos: stopped in the middle", one.ended and sorted(names(one.step("list", 1))) == sorted(f"{number}.png" for number in range(40)) and
          len(list(many.iterdir())) == 40, one.told)

    # Every file has the name that another one had before.
    before = one = run("ids", where=device_many, pictures=many, access="allow")
    for old, new in [(39, "last"), *((number, number + 1) for number in range(38, 9, -1)), ("last", 10), (3, "swap"), (4, 3), ("swap", 4)]:
        (many / f"{old}.png").rename(many / f"{new}.png")
    one = run("status,list,wait:8,ids", where=device_many, pictures=many, access="allow")
    check("photos: names that move on to the next file", one.ended and one.step("ids") == before.step("ids") and len(one.step("ids").splitlines()) == 40 and
          "from the folder 0, to the folder 0, taken away 0" in one.log, one.told)

    # An App that may only add by now: nothing leaves its library until it may see all of it again.
    (many / "0.png").rename(folder / "0.png")
    one = run("status,ask-add,save-as:另一张.png,wait:8", "--alert-answers", "0", where=device_many, pictures=many)
    two = run("status,list,wait:8,list", where=device_many, pictures=many, access="allow")
    check("photos: only adding takes nothing away", one.ended and "status 0, adding 0" in one.out and "add-asked 3" in one.out and (many / "另一张.png").is_file() and
          "taken away 0" in one.log and "taken away 1" not in one.log and len(names(two.step("list"))) == 41, [one.told, two.told])
    check("photos: and later what is gone leaves", two.ended and "taken away 1" in two.log and "0.png" not in names(two.step("list", 1)) and
          len(names(two.step("list", 1))) == 40 and len(list(many.iterdir())) == 40, two.told)

    # The App is closed while they come in, more often than a file may fail.
    def files_of(where):
        return sorted(path.name for path in where.iterdir())

    device_closed = folder / "device-closed"
    ends = [run(f"list,wait:{seconds}", where=device_closed, pictures=many, access="allow") for seconds in (3, 3.5, 4, 4.5)]
    one = run("list,count:40,wait:3,list", where=device_closed, pictures=many, access="allow")
    check("photos: closed in the middle", all(end.ended for end in ends) and one.ended and sorted(names(one.step("list", 1))) == files_of(many) and
          len(files_of(many)) == 40, [one.told, *(end.told for end in ends)])

    # Closed when assetsd has the next ones: it goes on for a moment without the services that went with the App, and what it
    # makes then has no name, no kind and no size. The runs end a moment after ten have come in, so that ten more are on their
    # way. The library keeps nothing of that, and all that the App has saved. Once more when none of them was.
    for turn in range(3):
        cut, device_cut = folder / f"cut-{turn}", folder / f"device-cut-{turn}"
        shutil.copytree(many, cut)
        first = run("save-as:自己的.png,ids,more:10,wait:0.15", where=device_cut, pictures=cut, access="allow")
        mine = [line for line in first.step("ids").splitlines() if line.endswith(" 自己的.png")]
        # An App that may only add would not get them back: nothing leaves.
        adds = run("status,ask-add,save-as:又一张.png,wait:6", "--alert-answers", "0", where=device_cut, pictures=cut)
        ends = [first, *(run(f"more:10,wait:{seconds}", where=device_cut, pictures=cut, access="allow") for seconds in (0.25, 0.35))]
        one = run("list,count:42,wait:3,list,ids", where=device_cut, pictures=cut, access="allow")
        again = [int(count) for end in (*ends, one) for count in re.findall(r"^\[photos\] (\d+) that were not finished begin again", end.log, re.M)]
        if again:
            break
    told = [f"begun again {again}", one.told, *(end.told for end in ends)]
    check("photos: only adding leaves alone what was on its way", adds.ended and "status 0, adding 0" in adds.out and "add-asked 3" in adds.out and
          adds.compared and "taken away 0" in adds.log and "begin again" not in adds.log and (cut / "又一张.png").is_file(), adds.told)
    check("photos: closed while assetsd has them", again and all(end.ended for end in ends) and one.ended and len(files_of(cut)) == 42 and
          sorted(names(one.step("list", 1))) == files_of(cut) and " | 0 | 0x0 | " not in one.step("list", 1), told)
    check("photos: what the App has saved stays", len(mine) == 1 and mine[0] in one.step("ids").splitlines(), [mine, *told])

    # Nothing to wait for.
    (folder / "empty").mkdir()
    one = run("ask,list", "--alert-answers", "0", where=folder / "device-empty", pictures=folder / "empty")
    check("photos: an empty folder", one.ended and "asked 3" in one.out and one.seconds < 40, one.told)

    # Two Apps with one folder. Two of its files are no pictures.
    count, second = len(list(photos.iterdir())), folder / "device-two"
    result = {}
    other = threading.Thread(target=lambda: result.update(two=run(f"ask,count:{count - 1},wait:12,list", where=second, access="allow")))
    other.start()
    one = run("status,list,wait:6,save,wait:8", pictures=photos)
    other.join()
    two = result["two"]
    check("photos: two Apps with one folder", one.ended and two.ended and "save: done" in one.out and len(list(photos.iterdir())) == count + 1 and
          len(names(two.step("list"))) == count - 1, [len(list(photos.iterdir())), count, one.told, two.told])

    # Only adding, with a library of its own.
    count, other = len(list(photos.iterdir())), folder / "device-add"
    one = run("status,ask-add,status,save:3,save-as:画的.png,wait:8", "--alert-answers", "0", where=other)
    check("photos: only adding", one.ended and "add-asked 3" in one.out and "status 0, adding 3" in one.step("status", 1) and "save: done" in one.out and
          len(list(photos.iterdir())) == count + 2, one.told)
    check("photos: which does not bring the folder over", "from the folder" not in one.log.replace("from the folder 0", ""), one.log[-3000:])
    put(photos / "画的.png", png(33, 44, (1, 1, 1)), WHEN + 600)
    one = run("status,save-as:又一张.png,wait:8", where=other)
    check("photos: nor take away what has changed", one.ended and "taken away 0" in one.log and "taken away 1" not in one.log and (photos / "又一张.png").is_file(), one.told)
    # The question comes while the folder is looked at only for what the App saves.
    one = run("status,save-as:第三张.png,wait:5,ask,list,wait:12,list", "--alert-answers", "0", where=other)
    listed = one.step("list", 1)
    check("photos: and then all of it", one.ended and "asked 3" in one.out and len(names(one.step("list"))) > 5 and names(listed).count("画的.png") == 1 and
          "  画的.png | 1 | 33x44 | " in listed, one.told)

    leftovers = [path.name for path in photos.rglob("*") if path.name.startswith("~")]
    check("photos: nothing unfinished in the folder", not leftovers, leftovers)
    return checks


def main() -> int:
    sys.stdout.reconfigure(encoding="utf8")
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--runner", type=Path, required=True)
    parser.add_argument("--shim", type=Path, required=True)
    parser.add_argument("--cache", type=Path, default=ROOT / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e")
    parser.add_argument("--scene-host", type=Path, required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="ipa-photos-", ignore_cleanup_errors=True) as directory:
        checks = verify(Path(directory), runner=args.runner.resolve(), shim=args.shim.resolve(), cache=args.cache, scene_host=args.scene_host)
    for name, passed, detail in checks:
        print("PASS" if passed else "FAIL", name, "" if passed else detail if isinstance(detail, str) else "\n".join(map(str, detail)))
    return 0 if all(passed for _, passed, _ in checks) else 1


if __name__ == "__main__":
    raise SystemExit(main())
