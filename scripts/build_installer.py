"""把 build_release.py 做出的发布包做成一个双击就能安装的 exe。

build_installer.py 发布包目录 输出.exe

程序是 src/installer/installer.cpp，不依赖任何运行库；发布包压成 zip 接在后面，末尾记着位置、大小和 SHA-256。
安装时不需要管理员权限，也不往注册表里写东西。
"""
import argparse
import hashlib
import io
import os
from pathlib import Path
import struct
import subprocess
import sys
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import studio_resources

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "src/installer/installer.cpp"
MINIZ = ROOT / ".build/native-deps/miniz"
WORK = ROOT / ".build/installer"
MANIFEST = """<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<assembly xmlns="urn:schemas-microsoft-com:asm.v1" manifestVersion="1.0">
  <dependency><dependentAssembly><assemblyIdentity type="win32" name="Microsoft.Windows.Common-Controls" version="6.0.0.0"
    processorArchitecture="amd64" publicKeyToken="6595b64144ccf1df" language="*"/></dependentAssembly></dependency>
  <trustInfo xmlns="urn:schemas-microsoft-com:asm.v3"><security><requestedPrivileges>
    <requestedExecutionLevel level="asInvoker" uiAccess="false"/></requestedPrivileges></security></trustInfo>
  <compatibility xmlns="urn:schemas-microsoft-com:compatibility.v1"><application>
    <supportedOS Id="{8e0f7a12-bfb3-4fe8-b9a5-48fd50a15a9a}"/></application></compatibility>
  <application xmlns="urn:schemas-microsoft-com:asm.v3"><windowsSettings>
    <dpiAwareness xmlns="http://schemas.microsoft.com/SMI/2016/WindowsSettings">PerMonitorV2</dpiAwareness>
    <longPathAware xmlns="http://schemas.microsoft.com/SMI/2016/WindowsSettings">true</longPathAware></windowsSettings></application>
</assembly>
"""


def tools() -> dict[str, str]:
    """编译环境，和 build_studio.ps1 用同一套 MSVC。"""
    where = Path(os.environ["ProgramFiles(x86)"]) / "Microsoft Visual Studio/Installer/vswhere.exe"
    found = subprocess.run([where, "-latest", "-products", "*", "-requires", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
                            "-property", "installationPath"], capture_output=True, text=True, check=True).stdout.strip()
    if not found:
        raise FileNotFoundError("未找到 MSVC x64 工具集")
    script = Path(found) / "VC/Auxiliary/Build/vcvars64.bat"
    lines = subprocess.run(f'cmd /u /s /c ""{script}" >nul 2>nul && set"', capture_output=True, check=True).stdout.decode("utf-16-le")
    return dict(line.split("=", 1) for line in lines.splitlines() if "=" in line and not line.startswith("=")) | {"VSLANG": "1033"}


def program() -> bytes:
    WORK.mkdir(parents=True, exist_ok=True)
    (WORK / "installer.manifest").write_text(MANIFEST, encoding="utf8")
    studio_resources.write(ROOT / ".build/studio-resources")
    icon = (ROOT / ".build/studio-resources/studio.ico").as_posix()
    (WORK / "installer.rc").write_text(f'#pragma code_page(65001)\n1 ICON "{icon}"\n1 24 "installer.manifest"\n' +
                                       studio_resources.version_block("安装 IPA Studio", "IPA-Studio-Setup.exe"), encoding="utf8")
    env = tools()
    run = lambda *words: subprocess.run([str(w) for w in words], cwd=WORK, env=env, check=True, shell=True, stdout=subprocess.DEVNULL)
    run("rc", "/nologo", "/fo", "installer.res", "installer.rc")
    run("cl", "/nologo", "/c", "/O1", "/MT", "/utf-8", "/DMINIZ_NO_ZLIB_COMPATIBLE_NAMES", MINIZ / "miniz.c")
    run("cl", "/nologo", "/c", "/O1", "/MT", "/std:c++20", "/EHsc", "/W4", "/WX", "/utf-8", "/DUNICODE", "/D_UNICODE", "/DNOMINMAX",
        "/DMINIZ_NO_ZLIB_COMPATIBLE_NAMES", "/I", MINIZ, SOURCE)
    run("link", "/nologo", "/SUBSYSTEM:WINDOWS", "/DEPENDENTLOADFLAG:0x800", "/OPT:REF", "/OPT:ICF", "/MANIFEST:NO", "/OUT:installer.exe",
        "installer.obj", "miniz.obj", "installer.res", "user32.lib", "gdi32.lib", "shell32.lib", "ole32.lib", "comctl32.lib", "bcrypt.lib", "uuid.lib")
    return (WORK / "installer.exe").read_bytes()


def pack(package: Path) -> bytes:
    body = io.BytesIO()
    with zipfile.ZipFile(body, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
        for file in sorted(package.rglob("*")):
            if file.is_file():
                archive.write(file, file.relative_to(package).as_posix())
    return body.getvalue()


def main() -> int:
    sys.stdout.reconfigure(encoding="utf8")
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("package", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    for name in ("app/IPAStudio/IPAStudio.exe", "先看这里.txt"):
        if not (args.package / name).is_file():
            parser.error(f"{args.package} 不是发布包：没有 {name}")
    if args.output.exists():
        parser.error(f"输出文件已存在：{args.output}")
    from build_release import Package
    Package(args.package).check()  # 再查一遍没有苹果文件和本机路径
    head, body = program(), pack(args.package)
    head += bytes(-len(head) % 4096)
    whole = head + body + struct.pack("<16sQQ32s", b"IPASTUDIO-PACK-1", len(head), len(body), hashlib.sha256(body).digest())
    args.output.write_bytes(whole)
    print(f"{args.output}：{len(whole) / 2**20:.1f} MB，SHA-256 {hashlib.sha256(whole).hexdigest()}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
