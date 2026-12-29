"""在一个刚生成的发布包里，用真实的 IPA Studio、运行器和苹果固件从头走一遍。

    python tests/verify_release.py 发布包目录 --probe .../StudioEnvironmentProbe.exe --out 新目录
        [--firmware 固件.ipsw [--interrupt]] [--download-megabytes 50] [--package 应用.ipa ...] [--network]

--interrupt 先在准备系统文件的途中取消两次、强行结束两次，每次都要收拾干净。
然后依次检查电脑、下载一小段再停下（两次，要能接着下）、用现成的固件准备系统文件、试运行、安装应用、
打开和关闭各两次。窗口开在看不见的桌面上（scripts/dev/hidden_desktop.py），不抢焦点。应用默认断网。
应用打开以后要能一直开着，画完就退出的测试样例不行；它不会被静音，所以请选开头没有声音的。
环境变量只留 Windows 自带的，等于没有装过任何开发工具的电脑。

发布包要由 scripts/build_release.py 生成，而且没有给人用过。准备好的系统文件、装好的应用和日志都留在里面。
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts/dev"))
import hidden_desktop  # noqa: E402

sys.path.insert(0, str(ROOT / "scripts"))
import firmware_sysctls  # noqa: E402

KEPT = ("SystemRoot", "SystemDrive", "windir", "ComSpec", "TEMP", "TMP", "USERPROFILE", "USERNAME", "LOCALAPPDATA", "APPDATA", "ProgramData",
        "ProgramFiles", "NUMBER_OF_PROCESSORS", "PROCESSOR_ARCHITECTURE", "OS")


def clean_environment() -> dict[str, str]:
    env = {name: os.environ[name] for name in KEPT if name in os.environ}
    system = env["SystemRoot"] + "\\System32"
    return env | {"PATH": f"{system};{env['SystemRoot']};{system}\\Wbem"}


def size(file: Path) -> int:
    try:
        return file.stat().st_size if file.is_file() else 0
    except OSError:  # 正好被删掉或改名
        return 0


def interrupt(release: Path, firmware: Path) -> None:
    """途中取消时脚本自己收拾；强行结束时来不及收拾，但 7-Zip 不能留着，下一次也要能从头做。"""
    command = [release / ".build/native/Release/python/python.exe", "-E", "-s", "-B", release / "scripts/setup_ios.py",
               "--json", "--cancel-on-stdin-eof", firmware]
    cache, sevenzip = release / ".build/dyld-cache", release / "tools/7-Zip/7z.exe"
    for kill, step in ((False, 4), (True, 4), (False, 5), (True, 7)):  # 4 是 7-Zip 在解包，5 和 7 是脚本自己在整理
        child = subprocess.Popen([str(part) for part in command], cwd=release, env=clean_environment(), stdin=subprocess.PIPE,
                                 stdout=subprocess.PIPE, stderr=subprocess.STDOUT, creationflags=subprocess.CREATE_NO_WINDOW)
        event = {}
        while event.get("step") != step:
            line = child.stdout.readline()
            if not line:
                raise RuntimeError(f"没有走到第 {step} 步：{event}")
            event = json.loads(line)
        time.sleep(3)
        begin = time.monotonic()
        child.kill() if kill else child.stdin.close()
        rest = child.stdout.read().decode("utf8").splitlines()
        code, took = child.wait(60), time.monotonic() - begin
        left = sorted(path.name for path in cache.iterdir())
        if not kill and (code != 3 or json.loads(rest[-1])["event"] != "cancelled" or left):
            raise RuntimeError(f"取消以后：退出码 {code}，留下 {left}，{rest[-1:]}")
        while kill:
            try:
                sevenzip.open("r+b").close()  # 还有进程在用它时打不开
                break
            except PermissionError:
                if time.monotonic() - begin > 10:
                    raise RuntimeError("脚本被强行结束，7-Zip 还在运行") from None
                time.sleep(0.1)
        print(f"第 {step} 步时{'强行结束' if kill else '取消'}：{took:.1f} 秒停下，留下 {left}")


def main() -> int:
    sys.stdout.reconfigure(encoding="utf8", line_buffering=True)
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("release", type=Path)
    parser.add_argument("--probe", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True, help="新目录，放日志和截图")
    parser.add_argument("--firmware", type=Path)
    parser.add_argument("--interrupt", action="store_true", help="准备系统文件的途中取消和强行结束各两次")
    parser.add_argument("--download-megabytes", type=int, default=0, help="真的从苹果官网下载这么多，两次")
    parser.add_argument("--package", type=Path, action="append", default=[])
    parser.add_argument("--stay-seconds", type=int, default=5, help="应用打开以后停留多久")
    parser.add_argument("--network", action="store_true", help="允许应用联网")
    args = parser.parse_args()
    release = args.release.resolve(strict=True)
    if not (release / "先看这里.txt").is_file() or (release / ".venv").exists() or (release / "app/IPAStudio/settings.json").exists():
        parser.error("这不是刚生成的发布包")
    # 测试程序里是界面的代码，不是包里那份 IPAStudio.exe。比源码旧，测的就是以前的界面。
    source = [*(ROOT / "src/studio").glob("*.cpp"), *(ROOT / "src/studio").glob("*.h"), ROOT / "tests/studio_environment_win.cpp"]
    if newer := [file.name for file in source if file.stat().st_mtime > args.probe.stat().st_mtime]:
        parser.error(f"{args.probe} 比界面的源码旧（{'、'.join(newer)}），要重新编译")
    if args.interrupt and (not args.firmware or (release / ".build/dyld-cache").exists()):
        parser.error("--interrupt 要有 --firmware，而且发布包里还没有准备过系统文件")
    catalogue = release / ".build/native/Release" / firmware_sysctls.FILENAME
    for member in ("scripts/firmware_sysctls.py", "licenses/xbyak.txt", "licenses/qtbase-6.8.3.txt",
                   "licenses/qt-LGPL-3.0.txt", "licenses/qt-GPL-3.0.txt", "licenses/7-Zip-LGPL-2.1.txt",
                   "licenses/boost-1.0.txt", "licenses/lzfse-BSD-3-Clause.txt", "licenses/dynarmic-0BSD.txt"):
        if not (release / member).is_file():
            parser.error(f"发布包缺少 {member}")
    if catalogue.exists() and not (release / ".build/dyld-cache").exists():
        parser.error("空白发布包不应包含从固件提取的内核查询表")
    out = args.out.absolute()
    (out / "shots").mkdir(parents=True)
    plan = {"shots": (out / "shots").as_posix(), "downloadMegabytes": args.download_megabytes, "staySeconds": args.stay_seconds,
            "network": args.network,
            "firmware": args.firmware.resolve(strict=True).as_posix() if args.firmware else "",
            "packages": [package.resolve(strict=True).as_posix() for package in args.package]}
    (out / "plan.json").write_text(json.dumps(plan, ensure_ascii=False), encoding="utf8")
    if args.interrupt:
        interrupt(release, args.firmware.resolve())
    marker, probe, log = release / ".studio-release-fixture", release / "app/IPAStudio" / args.probe.name, out / "run.log"
    marker.touch()
    shutil.copyfile(args.probe, probe)
    try:
        with hidden_desktop.Desktop() as desktop:
            child = desktop.start([probe, release, out / "plan.json"], release, clean_environment(), log)
            shown = peak = 0
            while (code := child.wait(1)) is None:
                peak = max(peak, sum(size(file) for name in (".build/dyld-cache", "firmware") for file in (release / name).rglob("*")))
                text = log.read_bytes()
                print(text[shown:text.rfind(b"\n") + 1].decode("utf8", "replace"), end="")
                shown = max(shown, text.rfind(b"\n") + 1)
            print(log.read_bytes()[shown:].decode("utf8", "replace"))
            print(f"系统文件和自动下载的固件，途中最多占 {peak / 1e9:.1f} GB")
    finally:
        marker.unlink()
        probe.unlink()
    if code == 0 and args.firmware:
        saved = release / ".build/dyld-cache/iPhone16,2-21D61/runner" / firmware_sysctls.FILENAME
        for path in (catalogue, saved):
            if not path.is_file() or hashlib.sha256(path.read_bytes()).hexdigest() != firmware_sysctls.SHA256:
                raise RuntimeError(f"准备后的内核查询表缺失或损坏：{path}")
    return code


if __name__ == "__main__":
    raise SystemExit(main())
