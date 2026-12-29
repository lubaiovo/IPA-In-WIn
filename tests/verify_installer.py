"""检查安装程序：全新安装、更新、装不了的情况和窗口。

    python tests/verify_installer.py 安装程序.exe 发布包目录 --out 新目录

发布包目录是做这个安装程序时用的那一份。不建快捷方式，也不打开装好的程序；窗口开在看不见的桌面上（scripts/dev/hidden_desktop.py）。
"""
from __future__ import annotations

import argparse
import ctypes
import os
import shutil
import struct
import subprocess
import sys
import threading
import time
from ctypes import wintypes
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts/dev"))
import hidden_desktop  # noqa: E402

user, gdi, kernel = ctypes.WinDLL("user32", use_last_error=True), ctypes.WinDLL("gdi32"), ctypes.WinDLL("kernel32", use_last_error=True)
for function, result, arguments in (
        (user.SetThreadDesktop, wintypes.BOOL, [wintypes.HANDLE]), (user.GetDlgItem, wintypes.HWND, [wintypes.HWND, ctypes.c_int]),
        (user.SendMessageW, ctypes.c_ssize_t, [wintypes.HWND, wintypes.UINT, ctypes.c_size_t, ctypes.c_void_p]),
        (user.PostMessageW, wintypes.BOOL, [wintypes.HWND, wintypes.UINT, ctypes.c_size_t, ctypes.c_ssize_t]),
        (user.GetDC, wintypes.HDC, [wintypes.HWND]), (user.ReleaseDC, ctypes.c_int, [wintypes.HWND, wintypes.HDC]),
        (user.PrintWindow, wintypes.BOOL, [wintypes.HWND, wintypes.HDC, wintypes.UINT]), (user.IsWindowVisible, wintypes.BOOL, [wintypes.HWND]),
        (user.IsWindowEnabled, wintypes.BOOL, [wintypes.HWND]), (gdi.CreateCompatibleDC, wintypes.HDC, [wintypes.HDC]),
        (gdi.CreateCompatibleBitmap, wintypes.HBITMAP, [wintypes.HDC, ctypes.c_int, ctypes.c_int]),
        (gdi.SelectObject, wintypes.HGDIOBJ, [wintypes.HDC, wintypes.HGDIOBJ]), (gdi.DeleteObject, wintypes.BOOL, [wintypes.HGDIOBJ]),
        (gdi.DeleteDC, wintypes.BOOL, [wintypes.HDC]),
        (gdi.GetDIBits, ctypes.c_int, [wintypes.HDC, wintypes.HBITMAP, wintypes.UINT, wintypes.UINT, ctypes.c_void_p, ctypes.c_void_p, wintypes.UINT]),
        (kernel.CreateFileW, wintypes.HANDLE, [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, ctypes.c_void_p, wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]),
        (kernel.CloseHandle, wintypes.BOOL, [wintypes.HANDLE])):
    function.restype, function.argtypes = result, arguments
PATH, BROWSE, LINKS, GO, QUIT, BAR, HEADING, LEAD, DETAIL = range(100, 109)  # Control in src/installer/installer.cpp


def content(folder: Path) -> dict[str, bytes]:
    return {file.relative_to(folder).as_posix(): file.read_bytes() for file in folder.rglob("*") if file.is_file()}


def text(window: int) -> str:
    out = ctypes.create_unicode_buffer(4096)
    user.SendMessageW(window, 0x000D, 4096, ctypes.cast(out, ctypes.c_void_p))  # WM_GETTEXT
    return out.value


def picture(window: int, target: Path) -> None:
    time.sleep(.5)  # 等它画完
    box = wintypes.RECT()
    user.GetWindowRect(wintypes.HWND(window), ctypes.byref(box))
    width, height = box.right - box.left, box.bottom - box.top
    screen = user.GetDC(None)
    memory, bitmap = gdi.CreateCompatibleDC(screen), gdi.CreateCompatibleBitmap(screen, width, height)
    old = gdi.SelectObject(memory, bitmap)
    user.PrintWindow(window, memory, 2)  # PW_RENDERFULLCONTENT
    gdi.SelectObject(memory, old)
    head = ctypes.create_string_buffer(struct.pack("<IiiHHIIiiII", 40, width, -height, 1, 32, 0, 0, 0, 0, 0, 0))
    pixels = ctypes.create_string_buffer(width * height * 4)
    gdi.GetDIBits(memory, bitmap, 0, height, pixels, head, 0)
    target.write_bytes(struct.pack("<2sIHHI", b"BM", 54 + len(pixels.raw), 0, 0, 54) + head.raw[:40] + pixels.raw)
    gdi.DeleteObject(bitmap), gdi.DeleteDC(memory), user.ReleaseDC(None, screen)


class Checks:
    def __init__(self, setup: Path, package: Path, out: Path):
        self.setup, self.out, self.files, self.failed = setup, out, content(package), 0

    def say(self, name: str, good: bool, more: str = "") -> None:
        self.failed += not good
        print("PASS" if good else "FAIL", name, more, flush=True)

    def quiet(self, folder: Path | str, setup: Path | None = None) -> tuple[int, str]:
        done = subprocess.run([str(setup or self.setup), "--quiet", "--no-shortcuts", "--to", str(folder)], capture_output=True, timeout=600)
        return done.returncode, done.stderr.decode("utf8", "replace")

    def refused(self, name: str, folder: Path | str, words: str, setup: Path | None = None) -> None:
        code, said = self.quiet(folder, setup)
        self.say(name, code == 1 and words in said, said)

    def folders(self) -> None:
        fresh = self.out / "新 装"
        code, said = self.quiet(fresh)
        self.say("全新安装，每个文件和发布包一样", code == 0 and content(fresh) == self.files, said)

        own = {"app/IPAStudio/settings.json": b"{}", "app/studio.json": b'{"network":true}', "app/installed/apps/x/a": b"app",
               "app/sandboxes/native-devices/iphone13/save": b"save", ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e": b"cache",
               ".build/host-cache/translations/x.bin": b"code"}
        for name, data in own.items():
            (fresh / name).parent.mkdir(parents=True, exist_ok=True)
            (fresh / name).write_bytes(data)
        changed = "scripts/setup_ios.py"
        (fresh / changed).write_bytes(b"old")
        (fresh / "app/IPAStudio/IPAStudio.exe").chmod(0o444)  # 只读的也要换得掉
        code, said = self.quiet(fresh)
        self.say("更新换掉程序，应用、存档、设置和系统文件都留着", code == 0 and content(fresh) == self.files | own, said)

        (fresh / changed).write_bytes(b"old")
        before = content(fresh)
        last = max(self.files)  # 换到最后一个才失败
        held = kernel.CreateFileW(str(fresh / last), 0x80000000, 1, None, 3, 0, None)  # 别的程序在读，不让删
        self.refused("有文件被占用时说明原因", fresh, Path(last).name)
        kernel.CloseHandle(held)
        self.say("被占用时全部换回原来的，也不留下临时文件", content(fresh) == before)

        python = fresh / ".build/native/Release/python/python.exe"
        running = subprocess.Popen([python, "-c", "input()"], stdin=subprocess.PIPE)
        time.sleep(1)
        self.refused("里面的程序开着时不更新", fresh, "还开着")
        running.communicate(b"\n")
        self.say("程序开着时什么都没有改", content(fresh) == before)

        other = self.out / "有别的东西"
        other.mkdir()
        (other / "照片.jpg").write_bytes(b"mine")
        code, said = self.quiet(other)
        self.say("选了有别的文件的文件夹，就装在它里面新建的 IPA Studio", code == 0 and content(other / "IPA Studio") == self.files and
                 [f.name for f in sorted(other.iterdir())] == ["IPA Studio", "照片.jpg"], said)

        self.refused("不装到 Program Files", Path(os.environ["ProgramFiles"]) / "IPA Studio", "管理员")
        self.refused("路径太长", self.out / ("长" * 100), "太长")
        self.refused("没有这个盘", "Q:\\IPA Studio" if not Path("Q:\\").exists() else "B:\\IPA Studio", "盘")
        self.refused("不是本机磁盘", "\\\\localhost\\x", "本机磁盘")

        body = self.setup.read_bytes()
        for name, data in (("没有下载完", body[:len(body) // 2]), ("中间坏了一处", body[:len(body) // 2] + bytes([body[len(body) // 2] ^ 1]) + body[len(body) // 2 + 1:])):
            broken = self.out / f"{name}.exe"
            broken.write_bytes(data)
            target = self.out / f"{name}装到这里"
            self.refused(f"{name}的安装程序不动手", target, "重新下载", broken)
            self.say(f"{name}时没有留下文件夹", not target.exists())
            broken.unlink()

    def window(self) -> None:
        with hidden_desktop.Desktop() as desktop:
            thread = threading.Thread(target=self.drive, args=(desktop,))  # 发消息的线程要在同一个桌面上
            thread.start()
            thread.join()

    def drive(self, desktop) -> None:
        if not user.SetThreadDesktop(desktop.handle):
            raise ctypes.WinError(ctypes.get_last_error())
        until = lambda ready, seconds=300: next((True for _ in range(seconds * 20) if ready() or time.sleep(.05)), False)

        def opened():
            child = desktop.start([self.setup])
            found = lambda: next((w[0] for w in desktop.windows() if w[1] == child.pid and w[2] == "IPAStudioInstaller" and w[4]), 0)
            until(found, 30)
            return child, found()

        def choose(window, folder):
            words = ctypes.create_unicode_buffer(str(folder))
            user.SendMessageW(user.GetDlgItem(window, PATH), 0x000C, 0, ctypes.cast(words, ctypes.c_void_p))  # WM_SETTEXT
            user.SendMessageW(user.GetDlgItem(window, LINKS), 0x00F1, 0, None)  # BM_SETCHECK：不建快捷方式

        press = lambda window, control: user.PostMessageW(window, 0x0111, control, 0)  # WM_COMMAND
        said = lambda window, control: text(user.GetDlgItem(window, control))
        try:
            child, window = opened()
            picture(window, self.out / "1-打开.bmp")
            choose(window, "C:\\Windows\\IPA Studio")
            self.say("窗口：不能装的地方，按钮是灰的", not user.IsWindowEnabled(user.GetDlgItem(window, GO)) and "管理员" in said(window, DETAIL))
            picture(window, self.out / "2-不能装.bmp")
            target = self.out / "窗口装的"
            choose(window, target)
            press(window, GO)
            until(lambda: user.IsWindowVisible(user.GetDlgItem(window, BAR)), 10)
            picture(window, self.out / "3-正在装.bmp")
            until(lambda: said(window, GO) in ("打开", "重试"))
            picture(window, self.out / "4-装好了.bmp")
            self.say("窗口：装好了", said(window, HEADING) == "装好了" and content(target) == self.files, said(window, DETAIL))
            press(window, QUIT)
            self.say("窗口：点“完成”就关掉", child.wait(10) == 0)

            child, window = opened()
            choose(window, target)
            self.say("窗口：认出已有的，按钮变成“更新”", said(window, GO) == "更新" and "都会留着" in said(window, DETAIL))
            picture(window, self.out / "5-更新.bmp")
            stopped = self.out / "取消的"
            choose(window, stopped)
            press(window, GO)
            until(lambda: any(stopped.rglob("*.py")), 60)  # 已经写了一些
            press(window, QUIT)
            self.say("窗口：中途取消，什么都不留下", child.wait(60) == 0 and not stopped.exists())
        finally:
            child.kill()


def main() -> int:
    sys.stdout.reconfigure(encoding="utf8")
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("setup", type=Path)
    parser.add_argument("package", type=Path)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    args.out.mkdir(parents=True)
    checks = Checks(args.setup.resolve(), args.package.resolve(), args.out.resolve())
    checks.folders()
    checks.window()
    for folder in ("新 装", "有别的东西", "窗口装的"):
        shutil.rmtree(args.out / folder, ignore_errors=True)
    print("全部通过" if not checks.failed else f"{checks.failed} 项没过")
    return bool(checks.failed)


if __name__ == "__main__":
    raise SystemExit(main())
