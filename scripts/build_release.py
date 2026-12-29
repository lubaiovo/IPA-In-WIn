"""生成不用编译就能使用的发布包。

    python scripts/build_release.py 输出目录 --runner EXE --shim DYLIB [--zip]

包里只有本项目编译出的程序、可以再分发的运行库和许可证。苹果系统文件由使用者在
IPA Studio 的“环境检查”里自己从苹果官网取得。只按下面的清单复制，不扫描工作区；
复制完再自查一遍，混进苹果文件、别人的应用、存档或个人路径就报错。
"""
from __future__ import annotations

import argparse
import hashlib
import os
import shutil
import struct
import sys
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DEPS = ROOT / ".build/native-deps"
PROGRAMS = Path(os.environ["ProgramFiles"])
KITS = Path(os.environ["ProgramFiles(x86)"]) / "Windows Kits/10"
RUNNER = ".build/native/Release"
# 运行器按需调用的着色器翻译脚本，和首次准备系统文件的脚本。
SHADER_SCRIPTS = ("compile_metal_library.py", "compile_native_msl.py", "msl_to_hlsl.py", "metal_tessellation.py")
SETUP_SCRIPTS = ("setup_ios.py", "long_task.py", "prepare_system_files.py", "apfs_reader.py", "import_system_root.py",
                 "import_cryptex_frameworks.py", "extract_device_tree.py", "firmware_sysctls.py")
PYTHON_SKIP = {"test", "idlelib", "tkinter", "turtledemo", "ensurepip", "site-packages", "venv", "pydoc_data",
               "__pycache__", "lib2to3"}
LICENSES = {
    "dynarmic.txt": "dynarmic-a41c380/LICENSE.txt",
    "xbyak.txt": "dynarmic-a41c380/externals/xbyak/COPYRIGHT",
    "fmt.rst": "dynarmic-a41c380/externals/fmt/LICENSE.rst",
    "mcl.txt": "dynarmic-a41c380/externals/mcl/LICENSE",
    "robin-map.txt": "dynarmic-a41c380/externals/robin-map/LICENSE",
    "zycore.txt": "dynarmic-a41c380/externals/zycore/LICENSE",
    "zydis.txt": "dynarmic-a41c380/externals/zydis/LICENSE",
    "miniz.txt": "miniz/LICENSE",
    "powervr.md": "powervr-63f0098/LICENSE.md",
    "detex.txt": "detex-cab1158/LICENSE",
    "astc-encoder.txt": "astc-encoder-5.3.0/LICENSE.txt",
    "imgui.txt": "imgui-1.91.9b/LICENSE.txt",
}
FORBIDDEN_NAMES = ("sysctl-21d61.tsv", "dyld_shared_cache", "rootfs", "trustcache", "img4", "im4p", "d84ap", ".ipa", ".ipsw", ".dmg",
                   ".ttc", "pingfang", "settings.json", "studio.json", ".pdb", ".sqlite", ".csstore")


def newest(folder: Path, pattern: str) -> Path:
    found = sorted(folder.glob(pattern), key=lambda p: [int(n) if n.isdigit() else 0 for n in str(p).replace("\\", ".").split(".")])
    if not found:
        raise FileNotFoundError(f"{folder} 里没有 {pattern}")
    return found[-1]


def libzbitmap() -> Path:
    """开发目录里和系统文件放在一起；公开仓库里是 build_zbitmap.ps1 编出来的那份。"""
    for folder in (".build/compatibility/restore-21D61/libzbitmap", ".build/tools/libzbitmap"):
        if (ROOT / folder / "zbitmap.dll").is_file():
            return ROOT / folder
    raise FileNotFoundError("没有 zbitmap.dll，请先运行 scripts/build_zbitmap.ps1")


def test_app() -> Path:
    """“试运行”打开的自有测试应用。完整回归会编出它；没跑过就现在编，参数和 tests/verify_native_dyld.py 里的相同。"""
    app = ROOT / ".build/native-tests/signed/NativeSceneApp.app"
    if not (app / "NativeSceneApp").is_file():
        from build_native_dyld_sample import build_system_sample
        build_system_sample("NativeSceneApp", "scene_app.m", "-framework", "UIKit", "-framework", "CoreGraphics",
                            "-framework", "Foundation", "-lobjc", "-fobjc-arc")
    return app


def primer_app(scene: Path) -> Path:
    """自有的界面样例：装好后在后台跑一次，把系统界面要用的图形管线在用户的显卡上建好。"""
    app = scene.with_name("GraphicsPrimer.app")
    if not (app / "GraphicsPrimer").is_file():
        raise FileNotFoundError(f"没有 {app}，请先运行 scripts/dev/graphics_prep.py 编号 --build GraphicsPrimer 再拷到那里")
    return app


def imports(path: Path) -> set[str]:
    """PE 文件导入的 DLL 名（小写），用来核对随包的运行库是否带全。"""
    data = path.read_bytes()
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    sections, optional = struct.unpack_from("<H", data, pe + 6)[0], struct.unpack_from("<H", data, pe + 20)[0]
    table = [struct.unpack_from("<IIII", data, pe + 24 + optional + 40 * i + 8) for i in range(sections)]

    def at(rva: int) -> int:
        for size, start, raw, offset in table:
            if start <= rva < start + max(size, raw):
                return rva - start + offset
        raise ValueError(f"{path} 的导入表越界")
    directory = struct.unpack_from("<I", data, pe + 24 + 112 + 8)[0]
    names, entry = set(), at(directory) if directory else None
    while entry is not None:
        name = struct.unpack_from("<I", data, entry + 12)[0]
        if not name:
            break
        begin = at(name)
        names.add(data[begin:data.index(b"\0", begin)].decode("ascii").lower())
        entry += 20
    return names


class Package:
    def __init__(self, output: Path) -> None:
        self.output = output

    def put(self, source: Path, target: str) -> Path:
        destination = self.output / target
        if destination.exists():
            raise FileExistsError(destination)
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, destination)
        return destination

    def text(self, target: str, body: str) -> None:
        destination = self.output / target
        destination.parent.mkdir(parents=True, exist_ok=True)
        destination.write_bytes(body.replace("\r\n", "\n").replace("\n", "\r\n").encode("utf8"))

    def python(self, target: str) -> None:
        base = Path(sys.base_prefix)
        for source in (*base.glob("python*.dll"), *base.glob("vcruntime*.dll"), base / "python.exe"):
            self.put(source, f"{target}/{source.name}")
        for folder in ("DLLs", "Lib"):
            for source in (base / folder).rglob("*"):
                relative = source.relative_to(base)
                skip = PYTHON_SKIP.intersection(relative.parts) or source.suffix == ".pyc"
                if source.is_file() and not skip and not source.name.startswith(("_test", "_tkinter", "tcl", "tk")):
                    self.put(source, f"{target}/{relative.as_posix()}")
        self.put(base / "LICENSE.txt", "licenses/python.txt")

    def check(self) -> None:
        home = str(Path.home())
        private = [text.encode(code) for text in (home, home.replace("\\", "/")) for code in ("utf8", "utf-16-le", "mbcs")]
        for file in self.output.rglob("*"):
            if not file.is_file():
                continue
            name = file.relative_to(self.output).as_posix()
            if any(word in file.name.lower() for word in FORBIDDEN_NAMES):
                raise RuntimeError(f"发布包里不该有这个文件：{name}")
            data = file.read_bytes()
            if any(text in data for text in private):
                raise RuntimeError(f"文件里含有个人路径：{name}")
        # 除系统自带的以外，每个程序导入的 DLL 都要在它旁边。
        system = Path(os.environ["SystemRoot"]) / "System32"
        bundled = ("msvcp", "vcruntime", "concrt", "qt6")
        for folder in (RUNNER, "app/IPAStudio"):
            for file in (*(self.output / folder).glob("*.exe"), *(self.output / folder).glob("*.dll")):
                for dll in imports(file):
                    beside = (self.output / folder / dll).is_file()
                    if not beside and (dll.startswith(bundled) or not (dll.startswith("api-ms-") or (system / dll).is_file())):
                        raise RuntimeError(f"{file.name} 需要的 {dll} 没有带上")


def build(output: Path, runner: Path, shim: Path, scene: Path, studio: Path) -> None:
    # 缺东西时在建输出目录之前就报错。
    crt = newest(PROGRAMS / "Microsoft Visual Studio", "*/*/VC/Redist/MSVC/*/x64/Microsoft.VC*.CRT")
    zbitmap, scene_app, primer = libzbitmap(), test_app(), primer_app(scene)
    output.mkdir(parents=True)
    package = Package(output)

    package.put(runner, f"{RUNNER}/ipa-runner.exe")
    package.put(shim, ".build/native-guest/IPAShim.dylib")
    for name in ("Info.plist", "SceneHost", "PhotoFolder", "IPACaptureV1.mediacapture"):
        package.put(scene / name, f".build/native-guest/SceneHost.app/{name}")
    for name in ("Info.plist", "NativeSceneApp"):
        package.put(scene_app / name, f".build/native-guest/NativeSceneApp.app/{name}")
    for name in ("Info.plist", "GraphicsPrimer", "clip.mp4"):
        package.put(primer / name, f".build/native-guest/GraphicsPrimer.app/{name}")
    for name in ("D3D12Core.dll", "LICENSE.txt", "LICENSE-CODE.txt"):
        package.put(DEPS / "agility-1.614.1" / name, f"{RUNNER}/D3D12/{name}")
    for name in ("d3d10warp.dll", "LICENSE.TXT"):
        package.put(DEPS / "warp-1.0.23" / name, f"{RUNNER}/WARP/{name}")
    for name in ("msvcp140.dll", "msvcp140_atomic_wait.dll", "concrt140.dll", "vcruntime140.dll", "vcruntime140_1.dll"):
        package.put(crt / name, f"{RUNNER}/{name}")
    # 运行器从自己旁边的 dxc/ 装入汇编器；翻译脚本从它上一级目录按开发树的相对位置找 dxc.exe。
    for name in ("dxcompiler.dll", "dxil.dll"):
        package.put(KITS / "Redist/D3D/x64" / name, f"{RUNNER}/dxc/{name}")
    for name in ("dxc.exe", "dxcompiler.dll", "dxil.dll"):
        package.put(KITS / "Redist/D3D/x64" / name, f"{RUNNER}/.build/native-deps/dxc/bin/x64/{name}")
    package.python(f"{RUNNER}/python")
    for name in SHADER_SCRIPTS:
        package.put(ROOT / "scripts" / name, f"{RUNNER}/scripts/{name}")

    package.put(studio / "IPAStudio.exe", "app/IPAStudio/IPAStudio.exe")
    for name in ("Qt6Core.dll", "Qt6Gui.dll", "Qt6Widgets.dll", "Qt6Concurrent.dll", "platforms/qwindows.dll"):
        package.put(studio / name, f"app/IPAStudio/{name}")
    for name in ("msvcp140.dll", "msvcp140_1.dll", "msvcp140_2.dll", "msvcp140_atomic_wait.dll", "vcruntime140.dll", "vcruntime140_1.dll"):
        package.put(crt / name, f"app/IPAStudio/{name}")
    package.put(ROOT / "src/display_profiles.json", "src/display_profiles.json")
    package.text("app/apps/说明.txt", "这个文件夹存放应用安装包，请在 IPA Studio 里导入。\n")

    for name in SETUP_SCRIPTS:
        package.put(ROOT / "scripts" / name, f"scripts/{name}")
    for name in ("7z.exe", "7z.dll"):
        package.put(PROGRAMS / "7-Zip" / name, f"tools/7-Zip/{name}")
    package.put(PROGRAMS / "7-Zip/License.txt", "tools/7-Zip/License.txt")
    for name in ("zbitmap.dll", "LICENSE"):
        package.put(zbitmap / name, f"tools/libzbitmap/{name}")

    # Use the same reviewed inputs as the source publication. The separate
    # release checkout may still contain notices for an older build.
    for name in ("LICENSE", "NOTICE.md", "THIRD_PARTY.md"):
        package.put(ROOT / name, name)
    for name in ("dynarmic-0BSD.txt", "lzfse-BSD-3-Clause.txt", "boost-1.0.txt", "qtbase-6.8.3.txt"):
        package.put(ROOT / "LICENSES" / name, f"licenses/{name}")
    for name, source in LICENSES.items():
        # imgui 没有编进程序，只在开发目录的样例里用过，准备依赖的脚本也不下载它：没有就不带。
        if name != "imgui.txt" or (DEPS / source).is_file():
            package.put(DEPS / source, f"licenses/{name}")
    git = PROGRAMS / "Git/ucrt64/share/licenses"
    package.put(git / "libiconv/COPYING.LIB", "licenses/7-Zip-LGPL-2.1.txt")
    package.text("licenses/7-Zip-说明.txt",
                 "7-Zip 由 Igor Pavlov 开发。许可及 unRAR 限制见 tools/7-Zip/License.txt。\n"
                 "可按 7z.exe 的文件版本取得对应的源代码：https://www.7-zip.org/download.html\n")
    package.put(git / "libunistring/LICENSE.LIB", "licenses/qt-LGPL-3.0.txt")
    package.put(git / "libgcc/COPYING3", "licenses/qt-GPL-3.0.txt")
    package.text("licenses/qt-说明.txt",
                 "IPA Studio 以动态库方式使用 Qt 6.8.3（Core、Gui、Widgets、Concurrent、qwindows），未作修改，适用 LGPL 3.0。\n"
                 "Copyright (C) The Qt Company Ltd. and other contributors. 依赖声明见 qtbase-6.8.3.txt。\n"
                 "对应源码：https://download.qt.io/archive/qt/6.8/6.8.3/submodules/qtbase-everywhere-src-6.8.3.tar.xz\n"
                 "可以用自己编译的同版本 Qt 动态库替换 app/IPAStudio 里的 Qt6*.dll 和 platforms/qwindows.dll。\n")
    # Windows SDK 许可的“Distribution Requirements”要求最终用户接受同等保护的条款，所以正文和说明都随包。
    package.put(newest(KITS / "Licenses", "*/sdk_license.rtf"), "licenses/microsoft-windows-sdk.rtf")
    package.text("licenses/微软组件说明.txt",
                 "下面这些文件是微软的，原样附带，不适用本项目的 MIT 许可证：\n"
                 "- dxc 里的 dxcompiler.dll、dxil.dll：Windows SDK 的可再分发文件，条款见 microsoft-windows-sdk.rtf。\n"
                 "- msvcp140*.dll、vcruntime140*.dll 等：Visual C++ 运行库，适用 Microsoft Visual Studio 许可条款里的可分发代码部分。\n"
                 "- D3D12、WARP 目录：条款见各自目录里的许可文件。\n"
                 "使用或再分发这个程序，就表示你同意按上述条款使用这些文件：只在 Windows 上使用，不修改它们，不去掉里面的版权声明。\n")
    # 在压缩包里直接双击时，Windows 只取出这一个文件。cmd 读中文会错位，所以文件里只写 ASCII，用弹窗显示这句话。
    advice = "找不到程序文件。请先把压缩包整个解压，再双击解压出来的“打开 IPA Studio”。"
    escaped = "".join(c if c.isascii() else f"\\u{ord(c):04x}" for c in advice)
    package.text("打开 IPA Studio.cmd", "@echo off\n"
                 "if exist \"%~dp0app\\IPAStudio\\IPAStudio.exe\" goto open\n"
                 "powershell -NoProfile -Command \"Add-Type -AssemblyName System.Windows.Forms; "
                 f"[void][Windows.Forms.MessageBox]::Show([regex]::Unescape('{escaped}'), 'IPA Studio')\"\n"
                 "exit /b 1\n"
                 ":open\nstart \"\" \"%~dp0app\\IPAStudio\\IPAStudio.exe\"\n")
    package.text("先看这里.txt", (ROOT / "docs/RELEASE_README.txt").read_text(encoding="utf8"))
    package.check()


def compress(output: Path) -> Path:
    target = output.with_name(output.name + ".zip")
    with zipfile.ZipFile(target, "x", zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
        for file in sorted(output.rglob("*")):
            if file.is_file():
                archive.write(file, f"{output.name}/{file.relative_to(output).as_posix()}")
    return target


def main() -> int:
    sys.stdout.reconfigure(encoding="utf8", line_buffering=True)
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("output", type=Path, help="尚不存在的目录")
    parser.add_argument("--runner", type=Path, required=True)
    parser.add_argument("--shim", type=Path, required=True)
    parser.add_argument("--scene", type=Path, default=ROOT / ".build/native-guest/SceneHost.app")
    parser.add_argument("--studio", type=Path, default=ROOT / "app/IPAStudio")
    parser.add_argument("--zip", action="store_true")
    args = parser.parse_args()
    if args.output.exists():
        parser.error(f"输出目录已存在：{args.output}")
    build(args.output, args.runner, args.shim, args.scene, args.studio)
    files = [f for f in args.output.rglob("*") if f.is_file()]
    print(f"{args.output}：{len(files)} 个文件，{sum(f.stat().st_size for f in files) / 2**20:.0f} MB")
    if args.zip:
        target = compress(args.output)
        with target.open("rb") as stream:
            print(f"{target}：{target.stat().st_size / 2**20:.0f} MB，SHA-256 {hashlib.file_digest(stream, 'sha256').hexdigest()}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
