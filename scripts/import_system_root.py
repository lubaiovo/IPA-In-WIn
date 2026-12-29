"""在 Windows 上把 21D61 固件的基础系统卷直接转成 rootfs.tar，不需要 Mac。

    python scripts/import_system_root.py OS镜像.dmg BuildManifest.plist 输出.tar --zbitmap zbitmap.dll
    python scripts/import_system_root.py --compare 甲.tar 乙.tar

保留权限、属主、时间、符号链接和硬链接。只写 pack_system_root.py 列出的系统目录。
读取方式见 apfs_reader.py。镜像摘要不符就停下，不生成不完整的文件。
"""
from __future__ import annotations

import argparse
import collections
import contextlib
import hashlib
import re
import sys
import tarfile
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import apfs_reader  # noqa: E402
from long_task import Task  # noqa: E402

TREES = ("System", "Library", "usr", "bin", "sbin", "private/etc")
ROOT_LINKS = ("etc", "var", "tmp")


def wanted(name: str) -> bool:
    if any(part.startswith("._") for part in name.split("/")):
        return False
    return name in ROOT_LINKS or any(name == tree or name.startswith(tree + "/") for tree in TREES)


def convert(volume: Path, output: Path, sevenzip: Path, library: Path, task: Task) -> dict[str, int]:
    count: collections.Counter = collections.Counter()
    kinds = {tarfile.DIRTYPE: "目录", tarfile.SYMTYPE: "符号链接", tarfile.LNKTYPE: "硬链接", tarfile.REGTYPE: "文件"}
    with (contextlib.closing(apfs_reader.entries(volume, sevenzip, library, wanted, task)) as entries,
          tarfile.open(output, "w", format=tarfile.PAX_FORMAT, copybufsize=1 << 20) as archive):
        for info, body in entries:
            archive.addfile(info, body)
            count[kinds[info.type]] += 1
    return dict(count)


def summary(path: Path) -> dict:
    """每个路径的类型、权限、属主、链接目标和内容摘要；硬链接换成它指向的内容。"""
    out = {}
    with tarfile.open(path, "r:") as archive:
        for member in archive:
            name = re.sub(r"^\./", "", member.name).rstrip("/")
            entry = {"mode": member.mode & 0o7777, "owner": (member.uid, member.gid)}
            if member.isdir():
                entry["kind"] = "d"
            elif member.issym():
                entry.update(kind="l", target=member.linkname)
            elif member.islnk():
                entry.update(kind="-", data=out[re.sub(r"^\./", "", member.linkname)]["data"])
            else:
                entry.update(kind="-", data=(member.size, hashlib.file_digest(archive.extractfile(member), "sha256").digest()))
            out[name] = entry
    return out


def compare(first: Path, second: Path) -> int:
    a, b = summary(first), summary(second)
    print(f"{first.name}：{len(a)} 条；{second.name}：{len(b)} 条")
    problems = 0
    for title, names in (("只在前者", sorted(a.keys() - b.keys())), ("只在后者", sorted(b.keys() - a.keys()))):
        print(f"{title}：{len(names)}", *names[:40], sep="\n  ")
        problems += len(names)
    for key in ("kind", "data", "target", "mode", "owner"):
        names = [n for n in sorted(a.keys() & b.keys()) if a[n].get(key) != b[n].get(key)]
        print(f"{key} 不同：{len(names)}", *(f"{n}  {str(a[n].get(key))[:60]} | {str(b[n].get(key))[:60]}" for n in names[:15]),
              sep="\n  ")
        problems += len(names)
    return problems


def main() -> int:
    sys.stdout.reconfigure(encoding="utf8", line_buffering=True)
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("image", type=Path, nargs="?")
    parser.add_argument("manifest", type=Path, nargs="?")
    parser.add_argument("output", type=Path, nargs="?")
    parser.add_argument("--zbitmap", type=Path, help="导出 zbm_decompress 的 libzbitmap 动态库")
    parser.add_argument("--sevenzip", type=Path, default=Path("C:/Program Files/7-Zip/7z.exe"))
    parser.add_argument("--compare", type=Path, nargs=2)
    args = parser.parse_args()
    if args.compare:
        return 1 if compare(*args.compare) else 0
    if not (args.image and args.manifest and args.output and args.zbitmap):
        parser.error("需要镜像、BuildManifest、输出路径和 --zbitmap")
    if args.output.exists():
        parser.error(f"输出已存在：{args.output}")
    pending, task, begin = args.output.with_name(args.output.name + ".partial"), Task(3), time.monotonic()
    try:
        with tempfile.TemporaryDirectory(dir=args.output.parent, prefix="system-root-") as scratch:
            apfs_reader.check_image(args.image, args.manifest, "OS", task)
            task.step("volume", "解开镜像外壳")
            volume = apfs_reader.apfs_volume(args.image, Path(scratch) / "volume.apfs", args.sevenzip, task)
            task.step("files", "整理系统文件")
            count = convert(volume, pending, args.sevenzip, args.zbitmap, task)
        pending.rename(args.output)
    finally:
        pending.unlink(missing_ok=True)
    print(f"\n完成 {args.output}：{count}，用时 {time.monotonic() - begin:.0f} 秒")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
