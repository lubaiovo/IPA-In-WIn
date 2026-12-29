"""从 21D61 的 SystemOS 镜像取出 WebKit 资源和 usr/lib 下的独立动态库，可以同时取出共享缓存。

    python scripts/import_cryptex_frameworks.py SystemOS镜像.dmg BuildManifest.plist --zbitmap zbitmap.dll [--cache 缓存目录]

输出到缓存目录：root/（文件）、cryptex-symlinks.tsv（符号链接）、cryptex-modes.tsv（权限和属主）。
Windows 建符号链接要特别授权，所以链接只记在表里，由运行器还原给客体。已有的文件内容不同就停下。
"""
from __future__ import annotations

import argparse
import contextlib
import filecmp
import plistlib
import shutil
import sys
from pathlib import Path, PurePosixPath, PureWindowsPath

sys.path.insert(0, str(Path(__file__).resolve().parent))
import apfs_reader  # noqa: E402
from long_task import Task, patiently  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
FRAMEWORKS = tuple(PurePosixPath("System/Library") / name for name in (
    "PrivateFrameworks/WebCore.framework", "PrivateFrameworks/WebKitLegacy.framework",
    "Frameworks/WebKit.framework", "Frameworks/JavaScriptCore.framework"))
CRYPTEX_PATH = "/private/preboot/Cryptexes/OS"
SHARED_CACHE = "System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64e"


def is_library(name: str) -> bool:
    path = PurePosixPath(name)
    return path.parent == PurePosixPath("usr/lib") and path.suffix == ".dylib"


def is_resource(name: str) -> bool:
    return any(PurePosixPath(name).is_relative_to(base) for base in FRAMEWORKS)


def import_frameworks(image: Path, cache: Path, sevenzip: Path, library: Path, task: Task, shared_cache: bool = False) -> None:
    stage, mount = cache / "import-cryptex", cache / "root" / CRYPTEX_PATH.lstrip("/")
    links: dict[str, str] = {}
    files: dict[str, object] = {}
    select = lambda name: is_library(name) or is_resource(name) or shared_cache and name.startswith(SHARED_CACHE)
    stage.mkdir()
    try:
        with contextlib.closing(apfs_reader.entries(image, sevenzip, library, select, task)) as entries:
            for info, body in entries:
                path = PurePosixPath(info.name)
                if path.is_absolute() or ".." in path.parts or any(c in info.name for c in ":\t\r\n"):
                    raise ValueError(f"镜像里有不能写出的路径 {info.name!r}")
                if info.isdir():
                    continue
                if info.issym():
                    if not is_library(info.name) or "/" in info.linkname or not info.linkname.endswith(".dylib"):
                        raise ValueError(f"没有预料到的符号链接 {info.name} -> {info.linkname}")
                    links[path.name] = info.linkname
                    continue
                target = cache / path.name if info.name.startswith(SHARED_CACHE) else stage / info.name
                target.parent.mkdir(parents=True, exist_ok=True)
                if info.islnk():
                    shutil.copyfile(stage / info.linkname, target)
                else:
                    with target.open("xb") as sink:
                        shutil.copyfileobj(body, sink, 1 << 22)
                if target.is_relative_to(stage):
                    files[info.name] = info
        libraries = {PurePosixPath(name).name for name in files if is_library(name)}
        for alias in links:
            name, seen = alias, set()
            while name in links and name not in seen:
                seen.add(name)
                name = links[name]
            if name not in libraries:
                raise ValueError(f"系统库链接 {alias} 没有指向实际文件")
        for framework in FRAMEWORKS:
            identifier = plistlib.loads((stage / framework / "Info.plist").read_bytes()).get("CFBundleIdentifier")
            if identifier != "com.apple." + framework.stem:
                raise ValueError(f"{framework} 的标识是 {identifier}")
        tables = {
            "cryptex-symlinks.tsv": "".join(f"{CRYPTEX_PATH}/usr/lib/{name}\t{links[name]}\n" for name in sorted(links)),
            "cryptex-modes.tsv": "".join(f"{files[name].mode:o}\t{files[name].uid}\t{files[name].gid}\t{CRYPTEX_PATH}/{name}\n"
                                         for name in sorted(files, key=PureWindowsPath)),
        }
        for name, text in tables.items():
            (stage / name).write_text(text, encoding="utf8", newline="\n")
        moves = [(stage / name, mount / name) for name in files] + [(stage / name, cache / name) for name in tables]
        for source, target in moves:
            if target.exists() and target.name != "cryptex-modes.tsv" and not filecmp.cmp(source, target, shallow=False):
                raise ValueError(f"已有的文件内容不同：{target}")
        for source, target in moves:
            target.parent.mkdir(parents=True, exist_ok=True)
            patiently(source.replace, target)
    finally:
        patiently(shutil.rmtree, stage)


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf8", line_buffering=True)
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("image", type=Path, help="固件里的 Cryptex1,SystemOS 镜像")
    parser.add_argument("manifest", type=Path, help="同一固件的 BuildManifest.plist")
    parser.add_argument("--zbitmap", type=Path, required=True, help="导出 zbm_decompress 的 libzbitmap 动态库")
    parser.add_argument("--sevenzip", type=Path, default=Path("C:/Program Files/7-Zip/7z.exe"))
    parser.add_argument("--cache", type=Path, default=ROOT / ".build/dyld-cache/iPhone16,2-21D61")
    args = parser.parse_args()
    if not (args.cache / "dyld_shared_cache_arm64e").is_file():
        parser.error(f"这里没有共享缓存：{args.cache}")
    job = Task(2)
    apfs_reader.check_image(args.image, args.manifest, "Cryptex1,SystemOS", job)
    job.step("libraries", "取出系统库")
    import_frameworks(args.image, args.cache, args.sevenzip, args.zbitmap, job)
    print("\n完成")
