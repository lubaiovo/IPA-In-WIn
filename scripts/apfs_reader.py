"""在 Windows 上用 7-Zip 顺序读出 APFS 镜像里的文件，并解开它不支持的 ZBM 压缩。

7-Zip 按 iNode 顺序列出 APFS 卷，`x -so -sns` 按同一顺序输出文件内容和附加流，所以只需要一次
顺序读取，不在硬盘上展开几十万个文件。7-Zip 不会解 ZBM：这些文件的正文不输出，压缩块在紧跟
其后的 com.apple.ResourceFork 里，用 libzbitmap 解开。

遇到不认识的压缩方式、长度对不上就停下，不给出不完整的内容。
"""
from __future__ import annotations

import ctypes
import hashlib
import io
import plistlib
import stat
import struct
import subprocess
import tarfile
import threading
import time
from pathlib import Path

from long_task import Task

FORK = ":com.apple.ResourceFork"
# 7-Zip 自己能解、正文会照常输出的方式。
PLAIN = {"", "COPY-attr", "COPY-rsrc", "ZLIB-attr", "ZLIB-rsrc", "LZVN-attr", "LZVN-rsrc", "LZFSE-attr", "LZFSE-rsrc"}


def mode_bits(text: str) -> int:
    """7-Zip 打印的 `-rwxr-xr-x`，首字符是类型，不看。"""
    if len(text) != 10:
        raise ValueError(f"不认识的权限 {text!r}")
    mode = 0
    for i, char in enumerate(text[1:]):
        expected = "rwx"[i % 3]
        if char == expected or (i % 3 == 2 and char in "st"):
            mode |= 1 << (8 - i)
        if i in (2, 5) and char in "sS":
            mode |= stat.S_ISUID if i == 2 else stat.S_ISGID
        elif i == 8 and char in "tT":
            mode |= stat.S_ISVTX
        elif char not in (expected, "-"):
            raise ValueError(f"不认识的权限 {text!r}")
    return mode


def modified(text: str) -> int:
    # 7-Zip 按本机时区打印。
    seconds, _, _ = text.partition(".")
    return int(time.mktime(time.strptime(seconds, "%Y-%m-%d %H:%M:%S")))


def zbm_decoder(library: Path):
    decompress = ctypes.CDLL(str(library.resolve())).zbm_decompress
    decompress.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.c_size_t,
                           ctypes.POINTER(ctypes.c_size_t)]
    decompress.restype = ctypes.c_int
    return decompress


def unpack_blocks(data: bytes, size: int, decompress) -> bytes:
    # decmpfs 的 ZBM 资源分支：开头是小端偏移表，每 64 KiB 原文单独压缩成一块。
    count = (size + 65535) // 65536
    offsets = struct.unpack_from(f"<{count + 1}I", data)
    if offsets[0] != 4 * len(offsets) or offsets[-1] != len(data):
        raise ValueError("ZBM 偏移表不对")
    plain = bytearray()
    for begin, end in zip(offsets, offsets[1:]):
        if end <= begin:
            raise ValueError("ZBM 块的范围不对")
        block, expected = data[begin:end], min(65536, size - len(plain))
        if block[0] == 0xff:  # 压不动的块原样存放，前面加一个 0xff
            if len(block) != expected + 1:
                raise ValueError("ZBM 原样块的长度不对")
            plain.extend(block[1:])
            continue
        target, actual = ctypes.create_string_buffer(expected), ctypes.c_size_t()
        if decompress(target, expected, block, len(block), ctypes.byref(actual)) or actual.value != expected:
            raise ValueError("ZBM 块没有解完整")
        plain.extend(target.raw)
    return bytes(plain)


def listing(sevenzip: Path, image: Path, kind: str, task: Task) -> list[dict]:
    code, output, errors = task.run([sevenzip, "l", f"-t{kind}", "-slt", "-sns", "-sccUTF-8", image])
    if code:
        raise ValueError(f"7-Zip 读不出镜像清单：{errors[-400:].decode('utf8', 'replace')}")
    body = output.decode("utf8").replace("\r\n", "\n").split("\n----------\n", 1)[1]
    rows = (dict(line.split(" = ", 1) for line in block.split("\n") if " = " in line) for block in body.split("\n\n"))
    return [row for row in rows if row.get("Path")]


class Output:
    """7-Zip 的标准输出。错误输出由另一个线程收，免得两根管道互相等待。"""

    def __init__(self, command: list, task: Task):
        self.task, self.process = task, task.start(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        self.errors: list[bytes] = []
        self.thread = threading.Thread(target=lambda: self.errors.extend(self.process.stderr), daemon=True)
        self.thread.start()

    def __enter__(self) -> "Output":
        return self

    def __exit__(self, *_) -> None:
        if self.process.poll() is None:
            self.process.kill()
        self.thread.join()
        self.task.forget(self.process)

    def read(self, count: int) -> bytes:
        data = self.process.stdout.read(count)
        self.task.advance(len(data))
        if len(data) != count:
            raise ValueError("7-Zip 的输出提前结束：" + self.messages()[-400:])
        return data

    def skip(self, count: int) -> None:
        while count:
            count -= len(self.read(min(count, 1 << 20)))

    def messages(self) -> str:
        self.process.wait()
        self.thread.join()
        return b"".join(self.errors).decode("utf8", "replace")

    def finish(self, unsupported: int = 0) -> None:
        if self.process.stdout.read(1):
            raise ValueError("7-Zip 的输出比清单长，清单与内容没有对齐")
        lines = [line for line in self.messages().splitlines() if "ERROR" in line]
        self.task.check()
        other = [line for line in lines if "Unsupported Method" not in line]
        if other or len(lines) != unsupported or (self.process.returncode and not unsupported):
            raise ValueError(f"7-Zip 退出 {self.process.returncode}，报错 {len(lines)} 条，"
                             f"预期只有 {unsupported} 条 ZBM；其他：{other[:3]}")


class Body:
    """一个文件的正文，边读边从 7-Zip 的输出里取。要在取下一条之前读完。"""

    def __init__(self, stream: Output, size: int):
        self.stream, self.left = stream, size

    def read(self, count: int = -1) -> bytes:
        count = self.left if count < 0 else min(count, self.left)
        self.left -= count
        return self.stream.read(count) if count else b""


def entries(image: Path, sevenzip: Path, library: Path, select, task: Task):
    """按镜像里的顺序给出 (tarfile.TarInfo, 正文)。目录、符号链接和硬链接的正文是 None。

    select(路径) 决定要不要这一条；不要的只跳过，不占内存。调用方要用 contextlib.closing 包住，
    否则中途出错时 7-Zip 还占着镜像，后面删不掉它。
    """
    decompress, rows = zbm_decoder(library), listing(sevenzip, image, "APFS", task)
    size_of = lambda row: int(row.get("Size") or 0)
    # 目录没有正文，ZBM 文件的正文 7-Zip 不输出，其余都会按清单的大小输出。
    task.expect(sum(size_of(row) for row in rows if row.get("Alternate Stream") == "+"
                    or row["Mode"][0] != "d" and row.get("Method") != "ZBM-rsrc"))
    first_path: dict[str, str] = {}
    waiting: tuple[tarfile.TarInfo, int] | None = None
    unsupported = 0
    with Output([sevenzip, "x", "-so", "-sns", "-bd", "-tAPFS", "-sccUTF-8", image], task) as stream:
        for row in rows:
            path, size = row["Path"].replace("\\", "/"), size_of(row)
            if row.get("Alternate Stream") == "+":
                if waiting is not None and path == waiting[0].name + FORK:
                    info, length = waiting
                    waiting = None
                    yield info, io.BytesIO(unpack_blocks(stream.read(size), length, decompress))
                else:
                    stream.skip(size)
                continue
            if waiting is not None:
                raise ValueError(f"ZBM 文件缺少压缩块：{waiting[0].name}")
            kind, keep = row["Mode"][0], select(path)
            if kind not in "dl-":
                raise ValueError(f"不认识的条目类型 {row['Mode']!r}：{path}")
            info = tarfile.TarInfo(path)
            info.mode, info.mtime = mode_bits(row["Mode"]), modified(row["Modified"])
            info.uid, info.gid = int(row["User ID"]), int(row["Group ID"])
            if kind == "d":
                info.type = tarfile.DIRTYPE
            elif kind == "l":
                stream.skip(size)
                info.type, info.linkname = tarfile.SYMTYPE, row["Symbolic Link"].replace("\\", "/")
                if not info.linkname:
                    raise ValueError(f"符号链接没有目标：{path}")
            if kind != "-":
                if keep:
                    yield info, None
                continue
            method = row.get("Method", "")
            packed = method == "ZBM-rsrc"
            if not packed and method not in PLAIN:
                raise ValueError(f"不支持的压缩方式 {method}：{path}")
            unsupported += packed
            link = first_path.get(row["iNode"]) if keep else None
            if link is not None:
                info.type, info.linkname = tarfile.LNKTYPE, link
                yield info, None
            elif keep:
                first_path[row["iNode"]] = path
                info.size = size
                if packed:
                    waiting = (info, size)
                    continue
                body = Body(stream, size)
                yield info, body
                stream.skip(body.left)
                continue
            if not packed:
                stream.skip(size)
        if waiting is not None:
            raise ValueError(f"ZBM 文件缺少压缩块：{waiting[0].name}")
        stream.finish(unsupported)


def digests(manifest: Path, key: str) -> set[bytes]:
    """固件清单里这个镜像的 SHA-384。只接受 iPhone16,2 的 21D61。"""
    plist = plistlib.loads(manifest.read_bytes())
    if plist["ProductBuildVersion"] != "21D61" or "iPhone16,2" not in plist["SupportedProductTypes"]:
        raise ValueError("需要 iPhone16,2 的 21D61 固件清单")
    return {identity["Manifest"][key]["Digest"] for identity in plist["BuildIdentities"] if key in identity["Manifest"]}


def check_image(image: Path, manifest: Path, key: str, task: Task) -> None:
    hasher, expected = hashlib.sha384(), digests(manifest, key)
    task.step("verify_image", "核对镜像", image.stat().st_size)
    with image.open("rb") as stream:
        while block := stream.read(1 << 22):
            hasher.update(block)
            task.advance(len(block))
    if hasher.digest() not in expected:
        raise ValueError("镜像的 SHA-384 与 BuildManifest 不符")


def apfs_volume(image: Path, target: Path, sevenzip: Path, task: Task) -> Path:
    """SystemOS 镜像本身就是 APFS 容器（偏移 32 处是 NXSB）；OS 镜像外面还有一层压缩的 DMG。"""
    with image.open("rb") as stream:
        if stream.read(36)[32:] == b"NXSB":
            return image
    volumes = [row for row in listing(sevenzip, image, "Dmg", task) if row["Path"].endswith(".apfs")]
    if len(volumes) != 1:
        raise ValueError(f"DMG 里应当只有一个 APFS 分区，找到 {len(volumes)} 个")
    left = int(volumes[0]["Size"])
    task.expect(left)
    command = [sevenzip, "x", "-so", "-bd", "-tDmg", "-sccUTF-8", image, volumes[0]["Path"]]
    with Output(command, task) as stream, target.open("wb") as sink:
        while left:
            left -= sink.write(stream.read(min(left, 1 << 22)))
        stream.finish()
    return target
