"""准备 iOS 17.3.1 系统文件：从苹果官网下载固件、核对、解出需要的文件，放到正式位置。

发布包里不含任何苹果文件，它们由使用者自己从苹果取得。平时由 IPA Studio 的“环境检查”调用，
也可以在命令行运行：

    setup_ios.py               自动下载（可中断，下次接着下）
    setup_ios.py 固件.ipsw      使用已经下载好的固件，不会改动或删除它
    setup_ios.py --repair-catalogue  只补旧版缺少的查询表，无本地固件时从苹果取约 18 MB

只在工作区目录内写文件。自动下载的固件在成功后删除。已经准备好时什么都不做；已有的系统文件
不完整时先停下，加 --replace-incomplete 才会重新准备，新的一套就位以后才删旧的。
IPA Studio 用 --json --cancel-on-stdin-eof，输出格式见 long_task.py。
"""
from __future__ import annotations

import argparse
import contextlib
import ctypes
import filecmp
import hashlib
import http.client
import io
import json
import msvcrt
import os
import plistlib
import re
import shutil
import ssl
import struct
import sys
import tempfile
import traceback
import urllib.error
import urllib.parse
import urllib.request
import zipfile
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import apfs_reader  # noqa: E402
import prepare_system_files  # noqa: E402
import firmware_sysctls  # noqa: E402
from long_task import EXIT_CANCELLED, Cancelled, Failure, Task, explain, patiently  # noqa: E402
from prepare_system_files import RECORD, far  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
BESIDE = ("cryptex.trustcache", "StaticTrustCache.img4", "DeviceTree.d84ap", firmware_sysctls.FILENAME)
NAME = "iPhone16,2_17.3.1_21D61_Restore.ipsw"
URL = ("https://updates.cdn-apple.com/2024WinterFCS/fullrestores/052-41172/"
       "862B5126-5F46-49BB-9437-28B5BEE781D5/" + NAME)
SIZE = 8_134_184_261
WORKING_SPACE = 20 << 30  # 解包途中要同时放下系统卷和转换结果，实测最多占 17.4 GB
RETRIES, RETRY_SECONDS = 5, 10
GB = 10**9  # 和 IPA Studio 显示的大小用同一个单位
UNPACK_AGAIN = ("请先关掉 IPA Studio，把压缩包解压到别处，打开解压后的文件夹，"
                "把里面的内容全部复制到现在的程序文件夹，替换同名文件。应用、存档和系统文件都会留着。")
NOT_WRITABLE = "无法写入程序所在的文件夹。请把整个程序文件夹移到其他位置（比如 D 盘），不要放在系统文件夹或受保护的位置。"


class Workspace:
    def __init__(self, root: Path):
        cache = root / ".build/dyld-cache"
        self.root, self.runner = root, root / ".build/native/Release"
        self.system = cache / "iPhone16,2-21D61"
        self.pending, self.replaced = cache / "preparing", cache / "replaced"
        self.lock = root / ".build/preparing.lock"
        self.firmware = root / "firmware" / NAME
        self.part = self.firmware.with_name(NAME + ".part")

    def downloaded(self) -> int:
        return max(size_of(self.firmware), size_of(self.part))


def size_of(file: Path) -> int:
    return file.stat().st_size if file.is_file() else 0


def find(*candidates) -> Path | None:
    return next((Path(path) for path in candidates if path and Path(path).is_file()), None)


def find_sevenzip() -> Path | None:
    return find(ROOT / "tools/7-Zip/7z.exe", Path(os.environ.get("ProgramFiles", "C:/Program Files")) / "7-Zip/7z.exe")


def find_zbitmap() -> Path | None:
    return find(ROOT / "tools/libzbitmap/zbitmap.dll", ROOT / ".build/tools/libzbitmap/zbitmap.dll",
                ROOT / ".build/compatibility/restore-21D61/libzbitmap/zbitmap.dll")


# 检查 ------------------------------------------------------------------
def shared_cache_parts(main: Path) -> list[str]:
    """共享缓存主文件自己记着有哪些分片（dyld_cache_format.h：0x188 起是分片表的位置和条数，
    每条 56 字节，后 32 字节是文件名后缀）。"""
    with main.open("rb") as stream:
        stream.seek(0x188)
        offset, count = struct.unpack("<II", stream.read(8))
        stream.seek(offset)
        table = stream.read(56 * min(count, 1000))
    return [table[at + 24:at + 56].split(b"\0", 1)[0].decode("ascii") for at in range(0, len(table), 56)]


def missing(system: Path) -> list[str]:
    """缺少或大小不对的文件。没有准备记录的目录只能看主要文件和缓存分片在不在。"""
    system = far(system)
    main = "dyld_shared_cache_arm64e"
    try:
        files = json.loads((system / RECORD).read_text(encoding="utf8"))["files"]
    except FileNotFoundError:
        files = dict.fromkeys(("dyld", "rootfs.tar", main, "cryptex-modes.tsv", "cryptex-symlinks.tsv"))
        with contextlib.suppress(OSError, struct.error, UnicodeDecodeError):
            files |= dict.fromkeys(main + suffix for suffix in shared_cache_parts(system / main))
    except (OSError, ValueError, KeyError, TypeError):
        return [RECORD]

    def wrong(name: str, size: int | None) -> bool:
        try:
            return size not in (None, (system / name).stat().st_size)
        except OSError:
            return True
    return [name for name, size in files.items() if wrong(name, size)]


def valid_catalogue(path: Path) -> bool:
    return size_of(path) == firmware_sysctls.SIZE and hashlib.sha256(path.read_bytes()).hexdigest() == firmware_sysctls.SHA256


def place_beside(system: Path, runner: Path) -> list[str]:
    """四个小文件要放在运行器旁边。系统目录里留有一份，被误删时直接补回去。返回补不了的。"""
    absent = []
    for name in BESIDE:
        source, target = system / "runner" / name, runner / name
        if name == firmware_sysctls.FILENAME:
            # Repair in either direction. Never overwrite the only good copy.
            if valid_catalogue(target):
                if valid_catalogue(source):
                    continue
                source, target = target, source
                target.parent.mkdir(exist_ok=True)
            elif not valid_catalogue(source):
                absent.append(name)
                continue
        elif not source.is_file():
            if not target.is_file():
                absent.append(name)
            continue
        elif target.is_file() and filecmp.cmp(source, target, shallow=False):
            continue
        temporary = target.with_name(name + ".partial")
        shutil.copyfile(source, temporary)
        patiently(temporary.replace, target)
    return absent


def inspect(ipsw: Path) -> None:
    """选错文件时立刻说清楚，不必先读完 8 GB。通过以后仍会核对整个文件的摘要。"""
    if not ipsw.is_file():
        raise Failure("FIRMWARE_WRONG", f"找不到这个文件：{ipsw}。请重新选择固件文件。")
    size = ipsw.stat().st_size
    try:
        with zipfile.ZipFile(ipsw) as archive:
            manifest = plistlib.loads(archive.read("BuildManifest.plist"))
        version, build = manifest["ProductVersion"], manifest["ProductBuildVersion"]
        products = manifest["SupportedProductTypes"]
    except (zipfile.BadZipFile, KeyError, ValueError, plistlib.InvalidFileException) as error:
        if ipsw.suffix.lower() == ".ipsw" and size < SIZE:
            raise Failure("FIRMWARE_INCOMPLETE", f"这个固件文件不完整：现在 {size / GB:.1f} GB，"
                                                 f"应当是 {SIZE / GB:.1f} GB。请重新下载或选择完整固件。", error) from error
        raise Failure("FIRMWARE_WRONG", "这不是 iOS 固件文件。请选择 iPhone 15 Pro Max 的 iOS 17.3.1 固件（.ipsw）。", error) from error
    if build != "21D61" or "iPhone16,2" not in products:
        raise Failure("FIRMWARE_WRONG", f"这是 iOS {version}（{build}）的固件，用于 {'、'.join(products[:3])}。"
                                        "需要的是 iOS 17.3.1（21D61），用于 iPhone 15 Pro Max（iPhone16,2）。请重新选择正确的固件。")
    if size != SIZE:
        raise Failure("FIRMWARE_INCOMPLETE", f"这个固件的大小不对：现在 {size / GB:.2f} GB，应当是 {SIZE / GB:.2f} GB。"
                                             "请重新下载或选择完整固件。")


def check_tools(sevenzip: Path | None, zbitmap: Path | None, task: Task) -> None:
    advice = "可能被安全软件删掉了。" + UNPACK_AGAIN
    if not sevenzip or not sevenzip.is_file():
        raise Failure("TOOL_MISSING", "缺少解包工具 7-Zip，" + advice)
    code, output, errors = task.run([sevenzip, "i"])
    if code or b"APFS" not in output:
        raise Failure("TOOL_MISSING", "这个 7-Zip 不能读苹果的磁盘格式，请安装新版 7-Zip 后重试。", f"{sevenzip}：{errors[-300:]!r}")
    if not zbitmap or not zbitmap.is_file():
        raise Failure("TOOL_MISSING", "缺少解压组件 zbitmap.dll，" + advice)
    try:
        apfs_reader.zbm_decoder(zbitmap)
    except (OSError, AttributeError) as error:
        raise Failure("TOOL_MISSING", "无法加载解压组件 zbitmap.dll，" + advice, error) from error


def file_system(folder: Path) -> str:
    kernel = ctypes.WinDLL("kernel32")
    root, name = ctypes.create_unicode_buffer(300), ctypes.create_unicode_buffer(32)
    if not kernel.GetVolumePathNameW(str(folder), root, 300):
        return ""
    return name.value if kernel.GetVolumeInformationW(root, None, 0, None, None, None, name, 32) else ""


def check_disk(space: Workspace, needed: int) -> None:
    try:
        for folder in (space.system.parent, space.runner):
            folder.mkdir(parents=True, exist_ok=True)
            with tempfile.TemporaryFile(dir=folder) as probe:
                probe.write(b"0")
    except OSError as error:
        raise Failure("NOT_WRITABLE", NOT_WRITABLE, error) from error
    if file_system(space.root).upper() in ("FAT", "FAT32"):
        raise Failure("FAT32", "当前磁盘是 FAT32 格式，放不下超过 4 GB 的单个文件。请把整个程序文件夹移到 NTFS 格式的磁盘。")
    free = shutil.disk_usage(space.root).free
    if free < needed:
        raise Failure("NO_SPACE", f"磁盘空间不够：准备过程中需要 {needed / GB:.1f} GB，现在剩 {free / GB:.1f} GB，"
                                  f"还差 {(needed - free) / GB:.1f} GB。请先腾出空间，或把程序文件夹移到空间更大的磁盘。",
                      need=needed, free=free)


# 下载 ------------------------------------------------------------------
class KernelRanges(io.RawIOBase):
    """Seekable, bounded input for zipfile's ZIP64 directory and one kernel."""

    def __init__(self, task: Task):
        self.task = task
        self.position = 0
        self.remaining = 24 << 20
        self.url = urllib.parse.urlsplit(URL)
        if self.url.scheme != "https" or self.url.netloc != "updates.cdn-apple.com":
            raise ValueError("unexpected firmware origin")

    def seekable(self):
        return True

    def tell(self):
        return self.position

    def seek(self, offset, whence=os.SEEK_SET):
        base = {os.SEEK_SET: 0, os.SEEK_CUR: self.position, os.SEEK_END: SIZE}[whence]
        if not 0 <= base + offset <= SIZE:
            raise ValueError("invalid firmware offset")
        self.position = base + offset
        return self.position

    def read(self, size=-1):
        self.task.check()
        start = self.position
        count = SIZE - start if size < 0 else min(size, SIZE - start)
        if not count:
            return b""
        if count > self.remaining:
            raise ValueError("firmware range budget exceeded")
        self.remaining -= count
        # zipfile turns OSError on directory reads into BadZipFile. Preserve
        # the network diagnosis here before it reaches the ZIP parser.
        try:
            data = self.fetch(start, count)
        except (OSError, http.client.HTTPException) as error:
            raise Failure("NETWORK", "无法从苹果下载生成查询表所需的内核。请检查网络连接及电脑的日期和时间后重试，"
                                     "或点“选择已有的固件…”使用已有的 iOS 17.3.1 固件。", error) from error
        self.position += count
        return data

    def fetch(self, start, count):
        span = f"{start}-{start + count - 1}"
        # Never follow redirects or skip through an unbounded 200 response.
        headers = {"Range": "bytes=" + span, "Accept-Encoding": "identity", "User-Agent": "IPAStudio-setup"}
        with contextlib.closing(http.client.HTTPSConnection(self.url.hostname, timeout=15)) as connection:
            connection.request("GET", self.url.path, headers=headers)
            with connection.getresponse() as response:
                if (response.status != 206 or response.getheader("Content-Range") != f"bytes {span}/{SIZE}"
                        or response.getheader("Content-Length", str(count)) != str(count)
                        or response.getheader("Content-Encoding", "identity").lower() != "identity"):
                    raise Failure("KERNEL_RANGE", "苹果的下载服务器返回了意外的内容，已停止下载。请切换网络后重试，"
                                                  "或点“选择已有的固件…”选择已有的 iOS 17.3.1 固件。",
                                  f"HTTP {response.status}, Content-Range {response.getheader('Content-Range')!r}")
                data = bytearray()
                while len(data) < count:
                    block = response.read(min(256 << 10, count - len(data)))
                    if not block:
                        raise ConnectionError("incomplete kernel range")
                    data.extend(block)
                    self.task.advance(len(block))
        return bytes(data)


def download_catalogue(task: Task) -> bytes:
    task.step("kernel", "从苹果官网下载生成内核查询表所需的内核（约 18 MB）")
    try:
        with KernelRanges(task) as stream, zipfile.ZipFile(stream) as archive:
            entries = [item for item in archive.infolist() if item.filename == firmware_sysctls.KERNEL]
            if (len(entries) != 1 or entries[0].file_size != firmware_sysctls.KERNEL_SIZE
                    or entries[0].compress_type not in (zipfile.ZIP_STORED, zipfile.ZIP_DEFLATED)
                    or entries[0].compress_size > 19 << 20 or entries[0].flag_bits & 1):
                raise ValueError("unexpected kernel ZIP entry")
            with archive.open(entries[0]) as member:
                kernel = member.read(firmware_sysctls.KERNEL_SIZE + 1)
        task.step("finish", "核对内核并生成内核查询表")
        return firmware_sysctls.from_kernel(kernel, task.check)
    except (ValueError, zipfile.BadZipFile, NotImplementedError, struct.error, zlib.error) as error:
        raise Failure("KERNEL_CORRUPT", "下载的内核文件不完整或已损坏。请重试，或点“选择已有的固件…”选择 "
                                        "iPhone 15 Pro Max 的 iOS 17.3.1 固件。", error) from error


def request(have: int):
    """从 have 处开始读。返回的响应已经核对过来源和总长，内容正好接在已下载的部分后面。"""
    wanted = urllib.request.Request(URL, headers={"User-Agent": "IPAStudio-setup", "Range": f"bytes={have}-"})
    try:
        source = urllib.request.urlopen(wanted, timeout=30)
    except urllib.error.HTTPError as error:
        if error.code in (401, 403, 404, 410):
            raise Failure("FIRMWARE_GONE", "苹果现在不提供这个固件的下载。如果你已经有这个固件，请点“选择已有的固件…”选中它。", error) from error
        raise
    span = re.fullmatch(r"bytes (\d+)-\d+/(\d+)", source.headers.get("Content-Range") or "")
    if source.status == 206 and span and (int(span[1]), int(span[2])) == (have, SIZE):
        return source, 0
    if source.status == 200 and source.headers.get("Content-Length") == str(SIZE):
        return source, have  # 中途的代理不支持续传，从头发来：跳过已有的部分，不丢掉它
    source.close()
    raise Failure("NETWORK_NOT_APPLE", "下载到的内容不是苹果的固件，可能要先在浏览器里登录网络。"
                                       "请登录网络后重试；已下载的部分没有动。",
                  f"状态 {source.status}，Content-Range {source.headers.get('Content-Range')!r}，"
                  f"Content-Length {source.headers.get('Content-Length')!r}")


def fetch(part: Path, have: int, task: Task) -> int:
    source, skip = request(have)
    with source, part.open("ab") as sink:
        while skip:
            block = source.read(min(1 << 20, skip))
            if not block:
                return have
            task.check()
            skip -= len(block)
        while have < SIZE and (block := source.read(min(1 << 20, SIZE - have))):
            try:
                sink.write(block)
            except OSError as error:
                raise explain(error) from error
            have += len(block)
            task.advance(len(block))
    return have


def download(space: Workspace, task: Task) -> None:
    if size_of(space.firmware) == SIZE:
        return
    space.part.parent.mkdir(parents=True, exist_ok=True)
    have = size_of(space.part)
    if have > SIZE:
        space.part.unlink()
        have = 0
    task.step("download", "从苹果官网下载 iOS 17.3.1 固件", SIZE, have)
    failures = 0
    while have < SIZE:
        before, reason = have, "连接提前结束"
        try:
            have = fetch(space.part, have, task)
        except (OSError, http.client.HTTPException) as error:  # URLError 也是 OSError
            reason = error
            have = size_of(space.part)
            if isinstance(getattr(error, "reason", error), ssl.SSLCertVerificationError):  # 再试也一样
                raise Failure("NETWORK_CERTIFICATE", "无法确认连接的是苹果的服务器，因此没有下载。请检查电脑的日期和时间是否正确；"
                                                     "如果仍然不行，可以点“复制下载地址”，用浏览器下载后点“选择已有的固件…”选中它。",
                              error) from error
        if have == SIZE:
            break
        failures = 1 if have > before else failures + 1  # 一点没下来才算连续失败
        if failures > RETRIES:
            raise Failure("NETWORK", "下载多次中断，请检查网络连接。已下载的部分会保留，下次会接着下载。"
                                     "如果浏览器能正常访问苹果官网，也可以点“复制下载地址”，用浏览器下载后点“选择已有的固件…”选中它。", reason)
        task.note(f"网络连接中断，{RETRY_SECONDS} 秒后自动继续下载。已下载的部分会保留。")
        task.wait(RETRY_SECONDS)
    patiently(space.part.replace, space.firmware)


# 主流程 ----------------------------------------------------------------
@contextlib.contextmanager
def exclusive(space: Workspace):
    """界面和命令行都经过这里，两边同时准备会互相删文件。进程被结束时系统会自动松开。"""
    try:
        space.lock.parent.mkdir(parents=True, exist_ok=True)
        handle = space.lock.open("a+b")
    except OSError as error:
        raise Failure("NOT_WRITABLE", NOT_WRITABLE, error) from error
    with handle:
        try:
            msvcrt.locking(handle.fileno(), msvcrt.LK_NBLCK, 1)
        except OSError as error:
            raise Failure("BUSY", "另一个 IPA Studio 窗口或命令行程序正在准备系统文件。请等它完成后再试。", error) from error
        yield


def remove(folder: Path) -> None:
    if folder.exists():
        patiently(shutil.rmtree, far(folder))


def publish(space: Workspace) -> None:
    """新的一套全部就位才换名。中途断掉时，下次从这里接着做，不用重新解包。"""
    if absent := place_beside(space.pending, space.runner):
        raise Failure("EXISTING_INCOMPLETE", "准备出的系统文件不完整，缺少运行程序需要的小文件。请重新准备系统文件。", ", ".join(absent))
    if space.system.exists():
        remove(space.replaced)
        patiently(space.system.rename, space.replaced)
    patiently(space.pending.rename, space.system)


def runner_command(space: Workspace) -> list[Path | str]:
    """让运行器用固件里的苹果程序登记一次文件类型（native/src/main.cpp 的 --build-launch-services）。"""
    guest = space.root / ".build/native-guest"
    files = [space.runner / "ipa-runner.exe", guest / "SceneHost.app/SceneHost", guest / "IPAShim.dylib"]
    if not all(file.is_file() for file in files):
        return []
    return [files[0], files[1].parent, "--build-launch-services", "--dyld-cache", space.system / "dyld_shared_cache_arm64e",
            "--shim", files[2]]


def register_types(space: Workspace, task: Task) -> None:
    """应用靠这份登记认出文件类型，复制粘贴也要用它，大约 15 秒。系统文件这时已经可用，所以做不成不算失败：
    以后打开应用时，运行器会自己在旁边补做。"""
    if all((space.system / "launch-services" / name).is_file() for name in ("SystemContent.csstore", "LaunchServices.csstore")):
        return
    if command := runner_command(space):
        with contextlib.suppress(Cancelled, OSError):
            task.step("file_types", "登记文件类型")
            task.run(command)


def restore_catalogue(space: Workspace, ipsw: Path | None, task: Task) -> list[str]:
    """Restore just the catalogue. Never fall back to a full download."""
    if not ipsw and size_of(space.firmware) == SIZE:
        ipsw = space.firmware
    if ipsw:
        inspect(ipsw)
        prepare_system_files.verify(ipsw, task)
        task.step("finish", "准备内核查询表")
        with zipfile.ZipFile(ipsw) as archive:
            payload = firmware_sysctls.from_firmware(archive, task.check)
    else:
        payload = download_catalogue(task)
    task.check()
    backup = space.system / "runner" / firmware_sysctls.FILENAME
    backup.parent.mkdir(exist_ok=True)
    temporary = backup.with_suffix(".partial")
    temporary.write_bytes(payload)
    patiently(temporary.replace, backup)
    return place_beside(space.system, space.runner)


def setup(space: Workspace, ipsw: Path | None, sevenzip: Path | None, zbitmap: Path | None, replace: bool, task: Task,
          repair: bool = False, local_only: bool = False) -> None:
    with exclusive(space):
        limited = repair or local_only
        if limited and not space.system.is_dir():
            raise Failure("EXISTING_INCOMPLETE", "找不到系统文件。请打开 IPA Studio 的“环境检查”，"
                                                  "点“下载并准备”或“选择已有的固件…”先准备系统文件。")
        # A pending directory from an older release has no sysctl catalogue
        # and its old record does not mention one. Do not publish that set.
        waiting = (not limited and (space.pending / RECORD).is_file() and
                   valid_catalogue(space.pending / "runner" / firmware_sysctls.FILENAME) and not missing(space.pending))
        if not waiting:
            if space.system.is_dir():
                space.runner.mkdir(parents=True, exist_ok=True)
                # Old records omit the catalogue. Check both copies by digest.
                problems = [name for name in missing(space.system) if name != "runner/" + firmware_sysctls.FILENAME]
                problems = problems or place_beside(space.system, space.runner)
                if problems == [firmware_sysctls.FILENAME] and not local_only:
                    task.steps = 2 + bool(runner_command(space))
                    problems = restore_catalogue(space, ipsw, task)
                if not problems:
                    register_types(space, task)  # 刚才要是缺了小文件，打开应用时的补做也没有成
                    task.emit("done", text="系统文件已经齐全，不用再准备。")
                    return
                if limited:
                    raise Failure("EXISTING_INCOMPLETE", "系统文件有变化，无法直接补齐。请回到“环境检查”，按页面提示重新准备系统文件。",
                                  "\n".join(problems[:20]))
                if not replace:
                    raise Failure("EXISTING_INCOMPLETE", f"已有的系统文件不完整，少了或损坏了 {len(problems)} 个文件，"
                                                         "需要重新准备。请按页面提示重新准备系统文件。", "\n".join(problems[:20]))
            if ipsw:
                inspect(ipsw)
            task.step("check", "检查解包工具和磁盘空间")
            remove(space.pending)  # 上次中途停下留下的，不完整
            check_tools(sevenzip, zbitmap, task)
            check_disk(space, WORKING_SPACE + (0 if ipsw else SIZE - min(space.downloaded(), SIZE)))
            if not ipsw:
                download(space, task)
            try:
                prepare_system_files.prepare(ipsw or space.firmware, space.pending, sevenzip, zbitmap, task)
            except BaseException as error:
                if not ipsw and getattr(error, "code", "") == "FIRMWARE_CORRUPT":
                    space.firmware.unlink()  # 自己下载的坏文件留着，会让以后每次都停在同一个错误
                    error.text = "下载的固件已损坏，已经删除，请重新下载。"
                with contextlib.suppress(OSError):
                    remove(space.pending)
                raise
        publish(space)
        # 走到这里系统文件已经可用，剩下的只是清理，删不掉不算失败。
        with contextlib.suppress(OSError):
            remove(space.replaced)
        for leftover in (space.part, *(() if ipsw else (space.firmware,))):
            with contextlib.suppress(OSError):
                leftover.unlink(missing_ok=True)
        with contextlib.suppress(OSError):
            space.firmware.parent.rmdir()
        register_types(space, task)
        task.emit("done", text="系统文件准备好了。")


def stopped(space: Workspace, ipsw: Path | None) -> str:
    if ipsw:
        return "已停止。你选择的固件没有被改动，下次会从头开始解压。"
    have = space.downloaded()
    if have == SIZE:
        return "已停止。固件已经下载完成，下次不用重新下载。"
    text = f"{have / GB:.1f} GB" if have >= GB else f"{have / 10**6:.0f} MB"
    return "已停止。" if text == "0 MB" else f"已停止。已下载的 {text} 会保留，下次会接着下载。"


def main(space: Workspace | None = None) -> int:
    sys.stdout.reconfigure(encoding="utf8", line_buffering=True)
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("ipsw", type=Path, nargs="?")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--replace-incomplete", action="store_true", help="已有的系统文件不完整时重新准备")
    mode.add_argument("--repair-catalogue", action="store_true", help="只补内核查询表，不下载完整固件或重建系统目录")
    mode.add_argument("--restore-local", action="store_true", help="只用本地副本补回小文件，不联网")
    parser.add_argument("--sevenzip", type=Path, default=find_sevenzip())
    parser.add_argument("--zbitmap", type=Path, default=find_zbitmap())
    parser.add_argument("--json", action="store_true", help="每行输出一个 JSON 对象")
    parser.add_argument("--cancel-on-stdin-eof", action="store_true", help="标准输入关闭时停下并清理")
    args = parser.parse_args()
    space = space or Workspace(ROOT)
    task = Task(prepare_system_files.STEPS + (1 if args.ipsw else 2) + bool(runner_command(space)), args.json)
    if args.cancel_on_stdin_eof:
        task.cancel_on_stdin_eof()
    kernel = ctypes.WinDLL("kernel32")
    kernel.SetThreadExecutionState(0x80000001)  # 准备期间不自动睡眠，进程结束后自动恢复
    kernel.SetPriorityClass(ctypes.c_void_p(-1), 0x4000)  # 低于普通优先级，不妨碍同时用电脑；7-Zip 会继承
    try:
        setup(space, args.ipsw, args.sevenzip, args.zbitmap, args.replace_incomplete, task,
              args.repair_catalogue, args.restore_local)
    except (Cancelled, KeyboardInterrupt):
        task.emit("cancelled", text=stopped(space, args.ipsw))
        return EXIT_CANCELLED
    except Exception as error:
        traceback.print_exc()
        failure = explain(error)
        task.emit("error", code=failure.code, text=failure.text, detail=failure.detail, **failure.values)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
