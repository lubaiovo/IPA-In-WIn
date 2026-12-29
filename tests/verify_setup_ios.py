"""检查 scripts/setup_ios.py 的下载、续传、取消、加锁和收尾。

    .venv\\Scripts\\python.exe -B -X utf8 tests/verify_setup_ios.py

用本机临时网页服务和几 MB 的假固件，不连外网，不碰真实的系统文件。真正的解包由完整流程另外验证。
"""
from __future__ import annotations

import contextlib
import hashlib
import http.server
import json
import msvcrt
import os
import plistlib
import re
import ssl
import subprocess
import struct
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import prepare_system_files  # noqa: E402
import setup_ios  # noqa: E402
from long_task import Cancelled, Failure, Task  # noqa: E402

CONTENT = hashlib.shake_256(b"firmware").digest(3 << 20)
MAIN = "dyld_shared_cache_arm64e"
results: list[bool] = []


def check(name: str, passed: bool, detail: object = "") -> None:
    results.append(bool(passed))
    print(f"{'PASS' if passed else 'FAIL'} {name}" + ("" if passed else f"  {detail}"), flush=True)


class Server(http.server.ThreadingHTTPServer):
    """mode 决定怎么回答：range 正常续传；whole 不理 Range；login 返回网页；drop 只给响应头就断开；
    short 每次最多给 700000 字节；slow 慢慢发；其他数字当作状态码。"""

    def __init__(self):
        self.mode, self.seen = "range", []
        super().__init__(("127.0.0.1", 0), Handler)
        threading.Thread(target=self.serve_forever, daemon=True).start()

    def use(self, mode) -> None:
        self.mode, self.seen = mode, []


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *_):
        pass

    def do_GET(self):
        mode, begin = self.server.mode, int(re.search(r"\d+", self.headers.get("Range", "0"))[0])
        self.server.seen.append(begin)
        if isinstance(mode, int):
            return self.send_error(mode)
        if mode == "login":
            page = b"<html>please sign in</html>"
            self.send_response(200)
            self.send_header("Content-Length", str(len(page)))
            self.end_headers()
            return self.wfile.write(page)
        whole = mode.startswith("whole")
        body = CONTENT if whole else CONTENT[begin:]
        self.send_response(200 if whole else 206)
        self.send_header("Content-Length", str(len(body)))
        if not whole:
            self.send_header("Content-Range", f"bytes {begin}-{len(CONTENT) - 1}/{len(CONTENT)}")
        self.end_headers()
        self.close_connection = True
        with contextlib.suppress(OSError):
            if mode == "slow":
                for at in range(0, len(body), 20000):
                    self.wfile.write(body[at:at + 20000])
                    time.sleep(0.02)
            elif mode != "drop":
                self.wfile.write(body[:700_000] if mode in ("short", "whole-short") else body)


def fake_prepare(ipsw, output, sevenzip, zbitmap, task) -> None:
    task.step("verify", "核对固件", 1)
    if Path(ipsw).read_bytes() != CONTENT:
        raise Failure("FIRMWARE_CORRUPT", "固件坏了")
    (output / "runner").mkdir(parents=True)
    for name in ("dyld", "rootfs.tar", MAIN, *(f"runner/{name}" for name in setup_ios.BESIDE)):
        (output / name).write_bytes(b"new " + name.encode())
    prepare_system_files.record(output)


def configure(url: str) -> None:
    setup_ios.URL, setup_ios.SIZE = url, len(CONTENT)
    # Match the synthetic catalogue written by fake_prepare.
    table = setup_ios.firmware_sysctls
    payload = b"new runner/" + table.FILENAME.encode()
    table.SIZE, table.SHA256 = len(payload), hashlib.sha256(payload).hexdigest()
    setup_ios.WORKING_SPACE, setup_ios.RETRY_SECONDS = 1 << 20, 0.01
    setup_ios.check_tools = lambda *_: None
    prepare_system_files.prepare = fake_prepare


def attempt(space, ipsw=None, replace=False, events=None) -> str:
    """跑一次，返回 done、cancelled 或错误代码。"""
    task = Task(9, as_json=True)
    task.emit = lambda event, **fields: events is not None and events.append((event, fields))
    try:
        setup_ios.setup(space, ipsw, None, None, replace, task)
    except Cancelled:
        return "cancelled"
    except Failure as failure:
        return failure.code
    return "done"


def complete(space) -> bool:
    return (space.system.is_dir() and not setup_ios.missing(space.system) and not space.pending.exists()
            and all((space.runner / name).read_bytes() == b"new runner/" + name.encode() for name in setup_ios.BESIDE))


def firmware(path: Path, build: str, products: list[str], size: int = 0) -> Path:
    with zipfile.ZipFile(path, "w") as archive:
        archive.writestr("BuildManifest.plist", plistlib.dumps(
            {"ProductVersion": "17.4", "ProductBuildVersion": build, "SupportedProductTypes": products}))
        archive.writestr("padding", b"0" * size)
    return path


def alive(pid: int) -> bool:
    # 输出是系统编码，按字节比较。
    return str(pid).encode() in subprocess.run(["tasklist", "/FI", f"PID eq {pid}", "/NH"], capture_output=True,
                                               creationflags=subprocess.CREATE_NO_WINDOW).stdout


def run_downloads(folder: Path, server: Server) -> None:
    new = lambda name: setup_ios.Workspace(folder / name)

    space, events = new("fresh"), []
    check("fresh-download", attempt(space, events=events) == "done" and complete(space) and server.seen == [0], server.seen)
    check("own-firmware-removed-after-success", not space.firmware.parent.exists())
    steps = [fields for event, fields in events if event == "step"]
    check("steps-counted", [s["step"] for s in steps] == [1, 2, 3], steps)
    starts = [i for i, (event, _) in enumerate(events) if event == "step"]
    progress = [fields["done"] for event, fields in events[starts[1]:starts[2]] if event == "progress"]
    check("progress-is-real-bytes", progress == sorted(progress) and progress[-1:] == [len(CONTENT)], progress)

    server.use("range")
    check("already-ready-stays-offline", attempt(space) == "done" and not server.seen)

    space = new("resume")
    space.part.parent.mkdir(parents=True)
    space.part.write_bytes(CONTENT[:1_000_000])
    check("resume", attempt(space) == "done" and server.seen == [1_000_000] and complete(space), server.seen)

    server.use("short")
    space = new("short")
    check("short-replies-continue", attempt(space) == "done" and server.seen == [0, 700_000, 1_400_000, 2_100_000, 2_800_000],
          server.seen)

    server.use("whole")
    space = new("whole")
    space.part.parent.mkdir(parents=True)
    space.part.write_bytes(CONTENT[:1_000_000])
    check("server-without-range", attempt(space) == "done" and complete(space))
    server.use("whole-short")
    space = new("whole-short")
    space.part.parent.mkdir(parents=True)
    space.part.write_bytes(CONTENT[:1_000_000])
    code = attempt(space)
    check("server-without-range-keeps-partial", code == "NETWORK" and space.part.read_bytes() == CONTENT[:1_000_000], code)

    server.use("login")
    space = new("login")
    space.part.parent.mkdir(parents=True)
    space.part.write_bytes(CONTENT[:1_000_000])
    code = attempt(space)
    check("login-page", (code, len(server.seen), space.part.stat().st_size) == ("NETWORK_NOT_APPLE", 1, 1_000_000), code)

    server.use("drop")
    space = new("drop")
    code = attempt(space)
    check("no-data-gives-up", code == "NETWORK" and len(server.seen) == setup_ios.RETRIES + 1, (code, len(server.seen)))
    server.use(503)
    check("server-error-retries", attempt(new("busy")) == "NETWORK" and len(server.seen) == setup_ios.RETRIES + 1)
    server.use(404)
    check("gone-does-not-retry", attempt(new("gone")) == "FIRMWARE_GONE" and len(server.seen) == 1)

    space, opened = new("certificate"), []
    space.part.parent.mkdir(parents=True)
    space.part.write_bytes(CONTENT[:1_000_000])

    def distrust(*_, **__):
        opened.append(1)
        raise urllib.error.URLError(ssl.SSLCertVerificationError("certificate has expired"))
    real, urllib.request.urlopen = urllib.request.urlopen, distrust
    code = attempt(space)
    urllib.request.urlopen = real
    check("wrong-certificate-does-not-retry", (code, len(opened), space.part.stat().st_size) == ("NETWORK_CERTIFICATE", 1, 1_000_000), code)

    server.use("range")
    space = new("full")

    class Full(type(folder)):
        def open(self, *arguments, **options):
            stream = super().open(*arguments, **options)
            if "a" not in arguments[0]:
                return stream
            write, room = stream.write, [2]

            class Sink:
                __enter__ = lambda self: self
                __exit__ = lambda self, *_: stream.close()

                def write(self, block):
                    room[0] -= 1
                    if room[0] < 0:
                        raise OSError(28, "No space left on device")
                    return write(block)
            return Sink()
    space.part = Full(space.part)
    code = attempt(space)
    check("disk-full-is-not-a-network-error", code == "DISK_FULL" and len(server.seen) == 1 and space.part.stat().st_size > 0, code)

    server.use("range")
    space = new("corrupt")
    space.part.parent.mkdir(parents=True)
    space.part.write_bytes(b"x" * 1_000_000)
    code = attempt(space)
    check("corrupt-download-is-dropped", code == "FIRMWARE_CORRUPT" and not space.firmware.exists() and not space.pending.exists(), code)
    check("retry-after-corrupt-works", attempt(space) == "done" and complete(space))


def run_local(folder: Path, server: Server) -> None:
    server.use("range")
    new = lambda name: setup_ios.Workspace(folder / name)
    space = new("own")
    real, setup_ios.inspect = setup_ios.inspect, lambda _: None
    mine = folder / "mine.ipsw"
    mine.write_bytes(b"broken")
    check("own-firmware-never-deleted", attempt(space, mine) == "FIRMWARE_CORRUPT" and mine.read_bytes() == b"broken")
    mine.write_bytes(CONTENT)
    check("own-firmware", attempt(space, mine) == "done" and complete(space) and mine.exists() and not server.seen)
    setup_ios.inspect = real

    for name in setup_ios.BESIDE[:2]:
        (space.runner / name).unlink()
    check("small-files-restored-offline", attempt(space) == "done" and complete(space) and not server.seen)
    (space.system / "rootfs.tar").write_bytes(b"cut")
    check("truncated-file-found", setup_ios.missing(space.system) == ["rootfs.tar"])
    check("incomplete-asks-first", attempt(space) == "EXISTING_INCOMPLETE" and not server.seen
          and (space.system / "rootfs.tar").read_bytes() == b"cut")
    check("incomplete-replaced", attempt(space, replace=True) == "done" and complete(space) and not space.replaced.exists())

    server.use("range")
    space.system.rename(space.pending)
    for name in setup_ios.BESIDE:
        (space.runner / name).unlink()
    check("only-the-last-move-is-repeated", attempt(space) == "done" and complete(space) and not server.seen)

    space = new("locked")
    space.lock.parent.mkdir(parents=True)
    with space.lock.open("a+b") as handle:
        msvcrt.locking(handle.fileno(), msvcrt.LK_NBLCK, 1)
        space.pending.mkdir(parents=True)
        check("second-window-waits", attempt(space) == "BUSY" and space.pending.exists() and not server.seen)
    check("lock-released", attempt(space) == "done")

    # 登记文件类型是最后一步，做不成也不影响已经准备好的系统文件。
    def step_names(code: str) -> tuple[str, list[str]]:
        setup_ios.runner_command = lambda space: [sys.executable, "-c", code, space.system / MAIN]
        server.use("range")
        events = []
        result = attempt(new(f"types{len(code)}"), events=events)
        return result, [fields["name"] for event, fields in events if event == "step"]
    commands = setup_ios.runner_command
    check("no-runner-no-registration", commands(new("empty")) == [])
    wrote = folder / "registered"
    check("types-registered-from-ready-files",
          step_names(f"import pathlib,sys;assert pathlib.Path(sys.argv[1]).is_file();pathlib.Path({str(wrote)!r}).touch()")
          == ("done", ["check", "download", "verify", "file_types"]) and wrote.is_file())
    check("registration-failure-is-no-failure", step_names("raise SystemExit(3)")[0] == "done")
    # 系统文件已经在，只补运行器旁边的小文件时也要登记；登记过就不再做。
    space, events = new("restored"), []
    attempt(space)
    for name in setup_ios.BESIDE:
        (space.runner / name).unlink()
    result = attempt(space, events=events)
    check("restored-files-register-types", result == "done" and complete(space) and
          [fields["name"] for event, fields in events if event == "step"] == ["file_types"])
    (space.system / "launch-services").mkdir()
    for name in ("SystemContent.csstore", "LaunchServices.csstore"):
        (space.system / "launch-services" / name).touch()
    events.clear()
    check("registered-once", attempt(space, events=events) == "done" and not [event for event, _ in events if event == "step"])
    setup_ios.runner_command = commands

    server.use("range")
    space, room = new("small"), setup_ios.WORKING_SPACE
    setup_ios.WORKING_SPACE = 1 << 60
    check("no-space-before-network", attempt(space) == "NO_SPACE" and not server.seen)
    setup_ios.WORKING_SPACE = room

    # 没有准备记录的旧目录：分片名单在主文件里。
    space = new("old")
    space.system.mkdir(parents=True)
    space.runner.mkdir(parents=True)
    table = b"".join(b"\0" * 24 + suffix.ljust(32, b"\0") for suffix in (b".01", b".02.dylddata"))
    (space.system / MAIN).write_bytes(b"dyld_v1  arm64e".ljust(0x188, b"\0") + struct.pack("<II", 0x200, 2)
                                      + b"\0" * (0x200 - 0x190) + table)
    for name in ("dyld", "rootfs.tar", "cryptex-modes.tsv", "cryptex-symlinks.tsv", MAIN + ".01", MAIN + ".02.dylddata"):
        (space.system / name).write_bytes(b"old")
    check("old-layout-needs-small-files", attempt(space) == "EXISTING_INCOMPLETE")
    for name in setup_ios.BESIDE:
        (space.runner / name).write_bytes(b"new runner/" + name.encode() if name == setup_ios.firmware_sysctls.FILENAME else b"old")
    check("old-layout-complete", attempt(space) == "done" and (space.runner / setup_ios.BESIDE[0]).read_bytes() == b"old")
    (space.system / (MAIN + ".02.dylddata")).unlink()
    check("old-layout-missing-part", setup_ios.missing(space.system) == [MAIN + ".02.dylddata"])

    def refused(path: Path) -> str:
        try:
            setup_ios.inspect(path)
        except Failure as failure:
            return failure.code
        return "accepted"
    check("other-model", refused(firmware(folder / "a.ipsw", "21E219", ["iPhone15,2"])) == "FIRMWARE_WRONG")
    good = firmware(folder / "b.ipsw", "21D61", ["iPhone16,2"], 5000)
    check("right-model-wrong-size", refused(good) == "FIRMWARE_INCOMPLETE")
    setup_ios.SIZE = good.stat().st_size
    check("right-firmware", refused(good) == "accepted")
    setup_ios.SIZE = len(CONTENT)
    good.write_bytes(good.read_bytes()[:3000])
    check("half-downloaded", refused(good) == "FIRMWARE_INCOMPLETE")
    (folder / "c.txt").write_bytes(b"hello")
    check("not-a-firmware", refused(folder / "c.txt") == "FIRMWARE_WRONG" == refused(folder / "none.ipsw"))
    check("tools-checked", next(iter(tool_codes(folder))) == "TOOL_MISSING")


def tool_codes(folder: Path):
    try:
        ORIGINAL_CHECK_TOOLS(folder / "7z.exe", None, Task())
        yield ""
    except Failure as failure:
        yield failure.code


ORIGINAL_CHECK_TOOLS = setup_ios.check_tools


def run_processes(folder: Path, server: Server) -> None:
    """另起一个进程，像 IPA Studio 那样读输出、关标准输入、强行结束。"""
    def start(name: str, stage: str) -> subprocess.Popen:
        return subprocess.Popen([sys.executable, "-B", "-X", "utf8", __file__, "--child", str(folder / name), server.url, stage],
                                stdin=subprocess.PIPE, stdout=subprocess.PIPE, encoding="utf8",
                                creationflags=subprocess.CREATE_NO_WINDOW)

    def until(process, event: str) -> dict:
        for line in process.stdout:
            fields = json.loads(line)
            if fields["event"] == event:
                return fields
        return {}
    server.use("slow")
    space = setup_ios.Workspace(folder / "cancel-download")
    space.part.parent.mkdir(parents=True)
    space.part.write_bytes(CONTENT[:1_000_000])
    process = start("cancel-download", "download")
    until(process, "progress")
    begin = time.monotonic()
    process.stdin.close()
    last = until(process, "cancelled")
    code, size = process.wait(20), space.part.stat().st_size
    check("cancel-download", code == 3 and f"已下载的 {size / 10**6:.0f} MB 会保留" in last.get("text", "") and 1_000_000 < size < len(CONTENT)
          and space.part.read_bytes() == CONTENT[:size] and time.monotonic() - begin < 5, (code, last, size))

    server.use("range")
    process = start("cancel-unpack", "unpack")
    child = int(until(process, "note")["text"])
    process.stdin.close()
    last, code = until(process, "cancelled"), process.wait(20)
    space = setup_ios.Workspace(folder / "cancel-unpack")
    check("cancel-unpack", code == 3 and "不用重新下载" in last.get("text", "") and not space.pending.exists()
          and space.firmware.exists() and not alive(child), (code, last, alive(child)))

    process = start("killed", "unpack")
    child = int(until(process, "note")["text"])
    running = alive(child)
    process.kill()
    process.wait(20)
    time.sleep(0.5)
    space = setup_ios.Workspace(folder / "killed")
    check("kill-leaves-no-child", running and not alive(child))
    check("restart-after-kill", space.pending.exists() and attempt(space) == "done" and complete(space))


def child(folder: str, url: str, stage: str) -> int:
    configure(url)

    def slow_prepare(ipsw, output, sevenzip, zbitmap, task):
        output.mkdir(parents=True)
        process = task.start([sys.executable, "-c", "import time; f = open(r'%s', 'wb'); time.sleep(60)" % (output / "held")],
                             stdout=subprocess.PIPE)
        try:
            while not (output / "held").exists():
                time.sleep(0.05)
            task.note(str(process.pid))
            process.stdout.read(1)
            task.check()
        finally:
            task.forget(process)
    if stage == "unpack":
        prepare_system_files.prepare = slow_prepare
    sys.argv = ["setup_ios.py", "--json", "--cancel-on-stdin-eof"]
    return setup_ios.main(setup_ios.Workspace(Path(folder)))


def run_constants() -> None:
    """IPA Studio 在下载之前就要说出大小、需要的空间和地址，它们写在它自己的源码里；说明书里也有地址。"""
    source = (ROOT / "src/studio/environment.h").read_text(encoding="utf-8")
    size = re.search(r"firmwareBytes = (\d+);", source)
    space = re.search(r"preparingBytes = (\d+)LL << (\d+);", source)
    address = re.search(r"firmwareAddress\[\] =([^;]+);", source)
    check("界面里写的固件大小与脚本相同", size and int(size[1]) == setup_ios.SIZE, size)
    check("界面里写的解包空间与脚本相同", space and int(space[1]) << int(space[2]) == setup_ios.WORKING_SPACE, space)
    check("界面里写的下载地址与脚本相同", address and "".join(re.findall(r'"([^"]*)"', address[1])) == setup_ios.URL, address)
    check("说明书里写的下载地址与脚本相同", setup_ios.URL in (ROOT / "docs/RELEASE_README.txt").read_text(encoding="utf-8").split())
    have = setup_ios.Workspace(Path("没有这个文件夹"))
    texts = {}
    for size in (0, 300_000, 88_100_000, 3_200_000_000):
        have.downloaded = lambda size=size: size
        texts[size] = setup_ios.stopped(have, None)
    check("停下以后写明已经下载的大小", texts[0] == texts[300_000] == "已停止。" and "已下载的 88 MB 会保留" in texts[88_100_000]
          and "已下载的 3.2 GB 会保留" in texts[3_200_000_000], texts)


def main() -> int:
    sys.stdout.reconfigure(encoding="utf8", line_buffering=True)
    run_constants()
    server = Server()
    server.url = f"http://127.0.0.1:{server.server_port}/firmware"
    configure(server.url)
    with tempfile.TemporaryDirectory(prefix="setup-ios-") as folder:
        for group in (run_downloads, run_local, run_processes):
            group(Path(folder), server)
    print(f"{sum(results)}/{len(results)} 通过")
    return 0 if all(results) else 1


if __name__ == "__main__":
    if "--child" in sys.argv:
        raise SystemExit(child(*sys.argv[2:]))
    os.environ["NO_PROXY"] = "127.0.0.1"
    raise SystemExit(main())
