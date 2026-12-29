"""OLE -> UIKit in a hidden runner. No clipboard, mouse, activation or external application.

Build the sample separately with --build. Pass --cases web or --cases controls to
exercise the system interactions separately from the custom delegate.
"""
import argparse
import ctypes as c
from ctypes import wintypes as w
import os
import plistlib
import shutil
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time

from verify_text_input import find_picture
from verify_pickers import png, bmp

ROOT = Path(__file__).resolve().parents[1]
WORK = ROOT / ".build/window-drop"
APP = WORK / "NativeWindowDrop.app"


class CopyData(c.Structure):
    _fields_ = (("tag", c.c_size_t), ("size", w.DWORD), ("data", c.c_void_p))


def peak_commit(process):
    # PROCESS_MEMORY_COUNTERS.PeakPagefileUsage. Includes all the simulated
    # system processes and translated code in this runner.
    class Counters(c.Structure):
        _fields_ = (("cb", w.DWORD), ("faults", w.DWORD), ("values", c.c_size_t * 8))
    info = Counters()
    info.cb = c.sizeof(info)
    if not c.WinDLL("kernel32").K32GetProcessMemoryInfo(w.HANDLE(process._handle), c.byref(info), info.cb):
        raise c.WinError()
    return info.values[-1] >> 20


def hdrop(*paths):
    return struct.pack("<IiiII", 20, 0, 0, 0, 1) + ("\0".join(map(str, paths)) + "\0\0").encode("utf-16-le")


def html(fragment):
    header = b"Version:1.0\r\nStartFragment:%010d\r\nEndFragment:%010d\r\n"
    at = len(header % (0, 0))
    return header % (at, at + len(fragment)) + fragment + b"\0"


def verify(args, folder):
    log = WORK / (args.cases + ".log")
    settings = folder / "display.json"
    release = args.release or args.runner.parent
    services = folder / "launch-services"
    shutil.copytree(args.cache.parent / "launch-services", services)
    settings.write_text('{"profile":"ipad","orientation":"landscape","refresh_hz":240}' if args.ipad else
                        '{"profile":"iphone13","orientation":"portrait"}')
    width, height = (1194, 834) if args.ipad else (390, 844)
    command = [args.runner, args.scene, "--client-app", APP, "--dyld-cache", args.cache, "--dyld-start",
               "--launchd-service", "com.apple.frontboard.systemappservices", "--device-state", folder / "device",
               "--launch-services", services, "--static-trust-cache", release / "StaticTrustCache.img4",
               "--cryptex-trust-cache", release / "cryptex.trustcache",
               "--shim", args.shim, "--hidden-window", "--mute-audio", "--fast-faults", "--host-cache", WORK / "cache",
               "--display-settings", settings, "--exec-timeout-ms", str(120000 + args.large_mib * 500)]
    if args.cases != "off":
        command.append("--drag-drop")
    if args.cases == "slow":
        command += ["--diag-env", "DROP_SLOW=1"]
    if args.cases == "web":
        command += ["--diag-env", "DROP_WEB=1"]
    if args.cases.startswith("source"):
        command += ["--diag-env", "DROP_SOURCE=" + args.cases.split("-")[-1]]
    command += ["--", "dev.ipaworkbench.native.nativewindowdrop"]
    with log.open("wb") as output:
        process = subprocess.Popen(command, stdout=output, stderr=subprocess.STDOUT, creationflags=subprocess.CREATE_NO_WINDOW,
                                   env=dict(os.environ, IPA_TEST_WINDOW_DROP="1"))
    try:
        def text():
            return log.read_bytes().decode("utf8", "replace").replace("\r", "")

        def wait(token, start=0, timeout=15):
            end = time.monotonic() + timeout
            while token not in text()[start:]:
                if process.poll() is not None or time.monotonic() > end:
                    raise AssertionError(f"missing {token!r}: {text()[-1600:]}")
                time.sleep(.025)

        wait("drop ready", timeout=70)
        user, picture = find_picture(process.pid, time.monotonic() + 15)
        user.GetParent.restype = w.HWND
        user.SendMessageTimeoutW.argtypes = (w.HWND, w.UINT, w.WPARAM, c.c_void_p, w.UINT, w.UINT, c.POINTER(c.c_size_t))

        def send(phase, fmt=13, data=b"", x=180, y=130):
            raw = c.create_string_buffer(struct.pack("<III", phase << 16 | fmt, round(x * 10000 / width),
                                                     round(y * 10000 / height)) + data)
            msg = CopyData(0x44524f500001, len(raw) - 1, c.addressof(raw))
            result = c.c_size_t()
            if not user.SendMessageTimeoutW(picture, 0x4A, 0, c.byref(msg), 2, 8000, c.byref(result)) or not result.value:
                raise AssertionError(f"phase {phase} failed ({process.poll()}): {text()[-1300:]}")
            return result.value == 2

        # RegisterDragDrop leaves this property on its window.
        user.GetPropW.restype = c.c_void_p
        assert bool(user.GetPropW(w.HWND(picture), "OleDropTargetInterface")) == (args.cases != "off")

        plain = "Hello 拖放🚲\0".encode("utf-16-le")

        def refused(fmt, data, why):
            # Not only later than the first answer.
            start = len(text())
            taken = send(1, fmt, data)
            for _ in range(12):
                time.sleep(.05)
                taken = taken or send(2)
            send(4)
            assert not taken and why in text()[start:], text()[start:][-1500:]

        def drop(fmt, data, expected, y=130, limit=5):
            start = len(text())
            accepted = send(1, fmt, data, y=y)
            deadline = time.monotonic() + limit
            while not accepted and time.monotonic() < deadline:
                time.sleep(.08)
                accepted = send(2, y=y)
            if not accepted or not send(3, fmt, data, y=y):
                send(4)
                raise AssertionError(f"refused {expected}: {text()[-1500:]}")
            wait(expected, start, timeout=15 + args.large_mib / 2)
            if y == 130:
                wait("conclude\n", start)
                lines = text()[start:].splitlines()
                for token in ["enter _UIDropSessionImpl", "preview", "animated", "end", "conclude"]:
                    assert lines.count(token) == 1, lines[-20:]
                assert lines.index("preview") < lines.index("animated") < lines.index("conclude")
                assert "unexpected name" not in lines
            print("OK", expected, flush=True)

        doc = folder / "doc.txt"
        doc.write_bytes(b"contents!")
        if args.cases.startswith("source"):
            area = w.RECT()
            user.GetClientRect(w.HWND(picture), c.byref(area))
            def post(message, x):
                coords = round(465 * area.bottom / height) << 16 | round(x * area.right / width)
                assert user.PostMessageW(w.HWND(picture), message, int(message != 0x202), coords)
            post(0x201, 100)
            wait("source requested")
            time.sleep(.7)
            for x in range(104, width + 75, 8):
                post(0x200, x)
                time.sleep(.04)
            time.sleep(1)
            post(0x202, width + 75)
            if args.cases == "source-restricted":
                # UIKit cancels it before it has begun, so there is no end either. The next one has to come up again.
                wait("source asked")
                time.sleep(.5)
                start = len(text())
                post(0x201, 100)
                wait("source requested", start)
                post(0x202, 100)
                assert "[drag] virtual file" not in text() and text().count("source begin") == text().count("source end")
            else:
                wait("source end 2")
                wait("[drag] virtual file Image.png" if args.cases == "source-image" else "[drag] virtual file Text.txt 16 bytes")
            print("OK", args.cases)
        elif args.cases == "web":
            wait("web ready")
            drop(13, plain, "web drop Hello 拖放🚲", 425, 10)
            drop(15, hdrop(doc), "web file doc.txt contents!", 515, 10)
        elif args.cases == "controls":
            drop(13, plain, "field Hello 拖放🚲", 240)
            drop(13, plain, "view Hello 拖放🚲", 305)
        elif args.cases == "off":
            raw = c.create_string_buffer(struct.pack("<III", 1 << 16 | 13, 5000, 1500) + plain)
            msg = CopyData(0x44524f500001, len(raw) - 1, c.addressof(raw))
            result = c.c_size_t()
            assert user.SendMessageTimeoutW(picture, 0x4A, 0, c.byref(msg), 2, 8000, c.byref(result)) and not result.value
            time.sleep(1)
            assert "enter " not in text() and "[drop]" not in text()
            print("OK without the option the window takes nothing")
        elif args.cases == "slow":
            # Each answer is late for the move that asked for it.
            taken = send(1, 13, plain, x=100)
            for i in range(60):
                time.sleep(.03)
                taken = send(2, x=101 + 2 * i)
            assert taken, text()[-1500:]
            assert send(3, 13, plain, x=230), text()[-1500:]
            wait("text Hello 拖放🚲")
            wait("conclude\n")
            assert text().count("perform ") == 1
            print("OK an App that answers late")
        elif args.cases == "names":
            (folder / "real").mkdir()
            subprocess.run(["cmd", "/c", "mklink", "/J", folder / "way", folder / "real"], check=True, capture_output=True,
                           creationflags=subprocess.CREATE_NO_WINDOW)
            behind = folder / "real/behind.txt"
            behind.write_bytes(b"12")
            twin = folder / "twin.txt"
            os.link(doc, twin)
            long = folder / ("长" * 120 + ".txt")  # 364 bytes of UTF-8, more than a name of iOS may have
            long.write_bytes(b"1234")
            open_one = folder / "open.txt"
            with open_one.open("wb") as handle:
                handle.write(b"12345")
                handle.flush()
                drop(15, hdrop(folder / "way/behind.txt", twin, long, open_one),
                     "received behind.txt 2 50")
                wait("received twin.txt 9 33")
                wait("received open.txt 5 53")
            shortened = [line for line in text().splitlines() if line.startswith("received 长")]
            assert len(shortened) == 1 and shortened[0].endswith(".txt 4 52"), shortened
            assert 200 < len(shortened[0].split()[1].encode()) <= 255, shortened
            print("OK names, links and a file that is open elsewhere")
        elif args.cases == "failures":
            kernel = c.WinDLL("kernel32", use_last_error=True)
            kernel.CreateFileW.restype = w.HANDLE
            kernel.CreateFileW.argtypes = (w.LPCWSTR, w.DWORD, w.DWORD, c.c_void_p, w.DWORD, w.DWORD, w.HANDLE)
            blocked = folder / "busy.txt"
            blocked.write_bytes(b"locked")
            # Shared with nobody, and being written. One that is only read that way does not change under the App.
            handle = kernel.CreateFileW(str(blocked), 0xC0000000, 0, None, 3, 0, None)
            assert handle != w.HANDLE(-1).value
            try:
                refused(15, hdrop(doc, blocked), "[drop] refused")
            finally:
                kernel.CloseHandle(w.HANDLE(handle))
            refused(15, hdrop(*([doc] * 1025)), "[drop] refused")
            refused(15, hdrop(doc)[:-2], "[drop] refused")  # missing the list terminator
            refused(15, hdrop(str(doc) + ":stream"), "[drop] refused")
            refused(15, hdrop(r"\\server\share\private"), "[drop] refused")
            refused(15, hdrop(folder / "absent"), "[drop] refused")
            assert "enter " not in text()
            # A link inside a folder would bring something along that nobody has dropped.
            (folder / "outside").mkdir()
            (folder / "outside/secret.txt").write_bytes(b"secret")
            (folder / "with").mkdir()
            subprocess.run(["cmd", "/c", "mklink", "/J", folder / "with/link", folder / "outside"], check=True, capture_output=True,
                           creationflags=subprocess.CREATE_NO_WINDOW)

            def lost(first, last):
                start, end = len(text()), time.monotonic() + 5
                taken = send(1, 15, hdrop(first))
                while not taken and time.monotonic() < end:
                    time.sleep(.08)
                    taken = send(2)
                assert taken, text()[start:]
                assert not send(3, 15, hdrop(last))
                wait("[drop] not taken", start)
                wait("exit\n", start)
                wait("end\n", start)
            lost(folder / "with", folder / "with")
            lost(doc, blocked)  # another selection than the one the App has seen
            assert "perform " not in text()
            print("OK failed selections and changed data object")
        elif args.cases == "many":
            files = [folder / f"file-{i}.txt" for i in range(300)]
            for f in files:
                f.write_bytes(b"abc")
            drop(15, hdrop(*files), "perform 300", limit=10)
            end = time.monotonic() + 60
            while text().count("received file-") < 300 and process.poll() is None and time.monotonic() < end:
                time.sleep(.05)
            assert all(f"received {file.name} 3 99\n" in text() for file in files)
        else:
            if args.cases == "custom":
                assert not send(1, 13, plain, x=20)
                wait("update 1\n")
                assert not send(2, x=370)
                wait("update 0\n")
                send(4)
                wait("exit\n")
                wait("end\n")
                assert "perform " not in text()
                # An editor saves a new copy at the same path before release.
                draft = folder / "draft.txt"
                draft.write_bytes(b"first")
                start = len(text())
                send(1, 15, hdrop(draft))
                wait("enter _UIDropSessionImpl", start)
                draft.rename(folder / "previous.txt")
                draft.write_bytes(b"second")
                assert not send(3, 15, hdrop(draft))
                wait("[drop] not taken", start)
                wait("end\n", start)
                assert "perform " not in text()[start:]
                drop(13, plain, "text Hello 拖放🚲")
                wait("hover data 0")
                assert "can 1 local=0 move=0" in text()
            if args.cases in ("custom", "media"):
                register = user.RegisterClipboardFormatW
                drop(register("UniformResourceLocatorW"), "https://drop.test/x\0".encode("utf-16-le"), "url https://drop.test/x")
                drop(register("HTML Format"), html(b"<b>drop</b>"), "html <b>drop</b>")
                drop(register("PNG"), png(17, 6, (50, 100, 200)), "image 17x6")
                drop(8, bmp(9, 5, (0, 0, 255))[14:], "image 9x5")
            if args.cases in ("custom", "files"):
                large = folder / "字 # %!.bin"
                size = args.large_mib << 20
                with large.open("wb") as stream:
                    for _ in range(args.large_mib):
                        stream.write(b"x" * (1 << 20))
                    stream.write(b"Z")
                tree = folder / "tree"
                (tree / "sub").mkdir(parents=True)
                (tree / "sub/a.txt").write_bytes(b"folder")
                before = peak_commit(process)
                drop(15, hdrop(large, tree, doc), f"received 字 # %!.bin {size + 1} 90")
                wait("received tree 6 114")
                wait("received doc.txt 9 33")
                print("peak commit MiB", before, peak_commit(process))
                with large.open("rb") as stream:
                    assert all(stream.read(1 << 20) == b"x" * (1 << 20) for _ in range(args.large_mib))
                    assert stream.read() == b"Z"
                assert (tree / "sub/a.txt").read_bytes() == b"folder"
                # Terminate the window while a new drag is hovering.
                send(1, 15, hdrop(doc))
        user.PostMessageW(w.HWND(user.GetParent(w.HWND(picture))), 0x10, 0, 0)
        assert process.wait(timeout=15) == 0, text()[-1500:]
    finally:
        if process.poll() is None:
            process.terminate()
            process.wait()


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--build", action="store_true")
    parser.add_argument("--large-mib", type=int, default=3)
    parser.add_argument("--ipad", action="store_true", help="in landscape at 240 Hz")
    parser.add_argument("--cases", choices=["custom", "media", "files", "failures", "names", "slow", "off", "many", "controls", "web",
                                           "source", "source-image", "source-restricted"], default="custom")
    for name in ("runner", "scene", "shim", "cache", "release"):
        parser.add_argument("--" + name, type=Path)
    args = parser.parse_args()
    WORK.mkdir(parents=True, exist_ok=True)
    if args.build:
        sys.path.insert(0, str(ROOT / "scripts"))
        from build_native_dyld_sample import build_system_sample
        build_system_sample(APP.stem, "window_drop.m", "-framework", "UIKit", "-framework", "Foundation",
                            "-framework", "WebKit", "-framework", "CoreGraphics", "-fobjc-arc", output_dir=WORK)
        info = plistlib.loads((APP / "Info.plist").read_bytes())
        info["UILaunchScreen"] = {}
        info["UIDeviceFamily"] = [1, 2]
        info["UISupportedInterfaceOrientations"] = ["UIInterfaceOrientation" + name for name in
                                                    ("Portrait", "LandscapeLeft", "LandscapeRight")]
        (APP / "Info.plist").write_bytes(plistlib.dumps(info))
    else:
        with tempfile.TemporaryDirectory(dir=WORK) as tmp:
            verify(args, Path(tmp))
