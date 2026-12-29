"""把苹果官方 IPSW 一次转成运行器需要的全部系统文件。只用 Windows，不需要 Mac 或手机。

    python scripts/prepare_system_files.py iPhone16,2_17.3.1_21D61_Restore.ipsw 输出目录 --zbitmap zbitmap.dll

输出目录：
    rootfs.tar、dyld、dyld_shared_cache_arm64e*、root/、cryptex-*.tsv   放进共享缓存目录
    runner/cryptex.trustcache、StaticTrustCache.img4、DeviceTree.d84ap、sysctl-21D61.tsv   放在 ipa-runner.exe 旁边
    prepared.json   每个文件的大小，以后用它判断系统文件是否完整

所有内容都来自固件，不含任何人手机上的数据。每个镜像先核对固件自带的摘要，不符就停下。
IPA Studio 和发布包里的入口是 setup_ios.py，它另外负责下载、续传和放到正式位置。
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import plistlib
import shutil
import sys
import tarfile
import time
import zipfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import apfs_reader  # noqa: E402
import extract_device_tree  # noqa: E402
import firmware_sysctls  # noqa: E402
import import_cryptex_frameworks  # noqa: E402
import import_system_root  # noqa: E402
from long_task import Failure, Task, patiently  # noqa: E402

IPSW_SHA256 = "696bb586dfe81b91b8690062826c8e8b2626074de1fb182e6e883550a2eb9fea"
STEPS = 7
RECORD = "prepared.json"


def far(path: Path) -> Path:
    """Windows 普通路径最长 260 个字符，系统库里的路径有 176 个，所以统一用不限长度的写法。"""
    text = os.path.abspath(path)
    return Path(text if text.startswith("\\\\") else "\\\\?\\" + text)


def verify(ipsw: Path, task: Task) -> None:
    task.step("verify", "核对固件", ipsw.stat().st_size)
    hasher = hashlib.sha256()
    with ipsw.open("rb") as stream:
        while block := stream.read(1 << 22):
            hasher.update(block)
            task.advance(len(block))
    if hasher.hexdigest() != IPSW_SHA256:
        raise Failure("FIRMWARE_CORRUPT", "固件校验失败：文件可能已损坏，或者不是 iPhone 15 Pro Max（iPhone16,2）的 "
                                          "iOS 17.3.1（21D61）固件。请重新下载或选择正确的固件。",
                      f"SHA-256 {hasher.hexdigest()}")


def copy_image(archive: zipfile.ZipFile, name: str, target: Path, expected: set[bytes], task: Task) -> Path:
    """取出一个镜像，边写边算摘要，省去再读一遍。"""
    hasher = hashlib.sha384()
    task.expect(archive.getinfo(name).file_size)
    with archive.open(name) as source, target.open("wb") as sink:
        while block := source.read(1 << 22):
            hasher.update(block)
            sink.write(block)
            task.advance(len(block))
    if hasher.digest() not in expected:
        raise ValueError(f"{name} 的 SHA-384 与 BuildManifest 不符")
    return target


def der(tag: int, body: bytes) -> bytes:
    size = len(body)
    length = bytes([size]) if size < 128 else (lambda n: bytes([0x80 | len(n)]) + n)(
        size.to_bytes((size.bit_length() + 7) // 8, "big"))
    return bytes([tag]) + length + body


def record(output: Path) -> None:
    files = {file.relative_to(output).as_posix(): file.stat().st_size for file in sorted(output.rglob("*")) if file.is_file()}
    pending = output / (RECORD + ".partial")
    pending.write_text(json.dumps({"build": "21D61", "firmware_sha256": IPSW_SHA256, "files": files}, indent=1), encoding="utf8")
    patiently(pending.replace, output / RECORD)


def prepare(ipsw: Path, output: Path, sevenzip: Path, zbitmap: Path, task: Task) -> None:
    verify(ipsw, task)
    output = far(output)
    output.mkdir(parents=True)
    scratch, beside = output / "temporary", output / "runner"
    scratch.mkdir()
    beside.mkdir()
    with zipfile.ZipFile(ipsw) as archive:
        manifest = scratch / "BuildManifest.plist"
        manifest.write_bytes(archive.read("BuildManifest.plist"))
        entries = next(i["Manifest"] for i in plistlib.loads(manifest.read_bytes())["BuildIdentities"]
                       if "OS" in i["Manifest"] and "Cryptex1,SystemOS" in i["Manifest"])
        path = lambda key: entries[key]["Info"]["Path"]
        digests = lambda key: apfs_reader.digests(manifest, key)

        task.step("system_image", "取出系统镜像")
        image = copy_image(archive, path("OS"), scratch / "os.dmg", digests("OS"), task)
        task.step("system_volume", "解开系统镜像")
        volume = apfs_reader.apfs_volume(image, scratch / "os.apfs", sevenzip, task)
        if volume != image:
            patiently(image.unlink)
        task.step("system_files", "整理系统文件")
        import_system_root.convert(volume, output / "rootfs.tar", sevenzip, zbitmap, task)
        patiently(volume.unlink)
        with tarfile.open(output / "rootfs.tar", "r:") as root:
            (output / "dyld").write_bytes(root.extractfile("usr/lib/dyld").read())

        task.step("library_image", "取出系统库")
        image = copy_image(archive, path("Cryptex1,SystemOS"), scratch / "cryptex.dmg", digests("Cryptex1,SystemOS"), task)
        task.step("library_files", "整理系统库")
        import_cryptex_frameworks.import_frameworks(image, output, sevenzip, zbitmap, task, shared_cache=True)
        patiently(image.unlink)

        task.step("finish", "准备内核查询表和运行所需的小文件")
        (beside / firmware_sysctls.FILENAME).write_bytes(firmware_sysctls.from_firmware(archive, task.check))
        (beside / "cryptex.trustcache").write_bytes(archive.read(path("Cryptex1,SystemTrustCache")))
        # 手机上的 IMG4 是这份 IM4P 加上该手机专属的签名清单。运行器只核对正文的固定摘要，
        # 这里只套同样的外壳，不带任何设备的签名清单。
        (beside / "StaticTrustCache.img4").write_bytes(
            der(0x30, der(0x16, b"IMG4") + archive.read(path("StaticTrustCache"))))
        tree = extract_device_tree.im4p_payload(archive.read(extract_device_tree.tree_member(archive)))
        if hashlib.sha256(tree).hexdigest() != extract_device_tree.EXPECTED_SHA256:
            raise ValueError("设备树摘要不符")
        (beside / "DeviceTree.d84ap").write_bytes(tree)
    patiently(shutil.rmtree, scratch)
    record(output)


def main() -> int:
    sys.stdout.reconfigure(encoding="utf8", line_buffering=True)
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("ipsw", type=Path)
    parser.add_argument("output", type=Path, help="尚不存在的目录")
    parser.add_argument("--zbitmap", type=Path, required=True)
    parser.add_argument("--sevenzip", type=Path, default=Path("C:/Program Files/7-Zip/7z.exe"))
    args = parser.parse_args()
    if args.output.exists():
        parser.error(f"输出目录已存在：{args.output}。请换一个不存在的目录。")
    begin = time.monotonic()
    try:
        prepare(args.ipsw, args.output, args.sevenzip, args.zbitmap, Task(STEPS))
    except BaseException:
        shutil.rmtree(far(args.output), ignore_errors=True)
        raise
    print(f"\n完成，用时 {time.monotonic() - begin:.0f} 秒")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
