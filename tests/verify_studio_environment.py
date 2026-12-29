"""离屏检查 IPA Studio 的环境检查、准备系统文件、试运行、运行状态、安装进度和占用空间。

先建一个临时应用库：假的运行器、假的准备脚本、模拟系统目录和几个只有文字的 IPA，再运行
StudioEnvironmentProbe.exe（tests/studio_environment_win.cpp）。只读取本机准备好的查询表。不联网，不碰用户的应用和存档。

    python tests/verify_studio_environment.py --probe .../StudioEnvironmentProbe.exe --out 新目录 [--shots]
"""
import argparse
import json
import os
from pathlib import Path
import plistlib
import shutil
import struct
import subprocess
import sys
import zipfile

ROOT = Path(__file__).resolve().parents[1]
QT = ROOT / ".build/native-deps/qt"
sys.path.insert(0, str(ROOT / "scripts"))
import setup_ios  # noqa: E402

CACHE = "dyld_shared_cache_arm64e"
SCRIPTS = ("compile_metal_library.py", "compile_native_msl.py", "msl_to_hlsl.py")

# 代替 scripts/setup_ios.py，按真正的协议说话（scripts/long_task.py），但什么也不下载。
PRETENDER = r'''
import json, os, shutil, sys, threading, time
from pathlib import Path
ROOT = Path(__file__).resolve().parents[1]
sys.stdout.reconfigure(encoding="utf-8", newline="\n")
def say(event, **more):
    print(json.dumps({"event": event, **more}, ensure_ascii=False), flush=True)
stop, act, total = threading.Event(), os.environ["IPA_TEST_SETUP"], 8134184261
def listen():
    while os.read(0, 1):
        pass
    if act != "deaf":
        stop.set()
threading.Thread(target=listen, daemon=True).start()
assert "--json" in sys.argv and "--cancel-on-stdin-eof" in sys.argv
say("step", step=1, steps=9, name="check", text="检查磁盘和工具", done=0, total=None)
if act == "progress":
    done = 3_200_000_000
    say("step", step=2, steps=9, name="download", text="从苹果官网下载 iOS 17.3.1 固件", done=done, total=total)
    begin = time.monotonic()
    while not stop.wait(0.1):
        if time.monotonic() - begin < 4:
            done += 1_200_000
            say("progress", done=done, total=total)
        elif begin:
            say("note", text="网络断了，10 秒后接着下载。已下载的部分不会丢。")
            begin = float("-inf")
            stop.wait()
            break
    time.sleep(0.4)
    say("cancelled", text="已停止。已经下载的部分会保留，下次接着下。")
    os._exit(3)
elif act == "liar":
    say("done", text="系统文件准备好了。")
elif act == "vanish":
    raise RuntimeError("测试：没有说完就出错")
elif act == "error":
    say("error", code="NO_SPACE", text="磁盘空间不够：需要 40 GB，现在剩 27 GB，还差 13.0 GB。",
        detail=f"PermissionError: [WinError 5] 拒绝访问。: {str(ROOT / 'firmware')!r} {ROOT}", need=0, free=0)
    os._exit(1)
elif act == "deaf":
    (ROOT / "setup.pid").write_text(str(os.getpid()))
    time.sleep(300)
elif act == "done":
    system = ROOT / ".build/dyld-cache/iPhone16,2-21D61"
    shutil.copytree(ROOT.parent / "system", system)
    for name in (system / "runner").iterdir():
        shutil.copyfile(name, ROOT / ".build/native/Release" / name.name)
    say("done", text="系统文件准备好了。")
elif act == "catalogue":
    assert "--repair-catalogue" in sys.argv and "--replace-incomplete" not in sys.argv
    name = "sysctl-21D61.tsv"
    for folder in (".build/dyld-cache/iPhone16,2-21D61/runner", ".build/native/Release"):
        shutil.copyfile(ROOT.parent / "system/runner" / name, ROOT / folder / name)
    say("done", text="系统文件准备好了。")
elif act == "restore":
    assert "--restore-local" in sys.argv
    for name in (ROOT / ".build/dyld-cache/iPhone16,2-21D61/runner").iterdir():
        shutil.copyfile(name, ROOT / ".build/native/Release" / name.name)
    say("done", text="系统文件准备好了。")
os._exit(0)
'''


def put(file, content=b"x"):
    file.parent.mkdir(parents=True, exist_ok=True)
    file.write_bytes(content)


def program(encrypted=None, fat=False):
    """假的主程序。encrypted 是 App Store 的加密标记，不给就只是一段文字；fat 里还有一份别的处理器的。"""
    if encrypted is None:
        return b"This is a text file. There is nothing to run.\n"
    command = struct.pack("<6I", 0x2C, 24, 0x4000, 0x4000, encrypted, 0)  # LC_ENCRYPTION_INFO_64
    arm64 = struct.pack("<8I", 0xFEEDFACF, 0x0100000C, 0, 2, 1, len(command), 0, 0) + command
    if not fat:
        return arm64
    table = struct.pack(">12I", 0xCAFEBABE, 2, 12, 9, 0x1000, 8, 12, 0x0100000C, 0, 0x4000, len(arm64), 14)
    return table.ljust(0x4000, b"\0") + arm64


def package(file, name, version="1.0", pieces=0, content=program(), size=100_000):
    bundle = f"Payload/{name}.app/"
    with zipfile.ZipFile(file, "w", zipfile.ZIP_STORED) as archive:
        archive.writestr(bundle + "Info.plist", plistlib.dumps(dict(
            CFBundleIdentifier=f"dev.ipaworkbench.environment.{name.lower()}", CFBundleExecutable=name, CFBundleDisplayName=name,
            CFBundlePackageType="APPL", CFBundleShortVersionString=version, CFBundleVersion="1",
            CFBundleSupportedPlatforms=["iPhoneOS"])))
        archive.writestr(bundle + name, content)
        for index in range(pieces):
            archive.writestr(f"{bundle}data/{index:04}.bin", os.urandom(size))


def shared_cache(suffixes):
    table = b"".join(struct.pack("<16sQ32s", b"", 0, suffix.encode()) for suffix in suffixes)
    return bytes(0x188) + struct.pack("<II", 0x200, len(suffixes)) + bytes(0x200 - 0x190) + table


def system_files(folder, recorded=True):
    """样子齐全的假系统文件：缓存主文件里的分片表是真的格式，内容没有意义。"""
    files = {"dyld": b"dyld", "rootfs.tar": b"root", CACHE: shared_cache([".01", ".02"]), CACHE + ".01": b"one",
             CACHE + ".02": b"two!", "cryptex-modes.tsv": b"modes", "cryptex-symlinks.tsv": b"links"}
    for name, content in files.items():
        put(folder / name, content)
    for name in setup_ios.BESIDE:
        if name == setup_ios.firmware_sysctls.FILENAME:
            data = ROOT / ".build/native/Release" / name
            assert setup_ios.valid_catalogue(data), f"请先用 setup_ios.py 准备 {data}"
            put(folder / "runner" / name, data.read_bytes())
        else:
            put(folder / "runner" / name, name.encode())
    if recorded:
        put(folder / setup_ios.RECORD, json.dumps({"files": {name: len(content) for name, content in files.items()}}).encode())


def library(folder, probe):
    put(folder / ".studio-environment-fixture")
    (folder / "app/apps").mkdir(parents=True)
    put(folder / "src/display_profiles.json", (ROOT / "src/display_profiles.json").read_bytes())
    release, guest = folder / ".build/native/Release", folder / ".build/native-guest"
    put(release / "ipa-runner.exe", probe.read_bytes())
    for file in (release / "D3D12/D3D12Core.dll", guest / "IPAShim.dylib", guest / "SceneHost.app/SceneHost",
                 guest / "SceneHost.app/Info.plist", guest / "NativeSceneApp.app/NativeSceneApp", *(folder / "scripts" / s for s in SCRIPTS)):
        put(file)
    put(folder / "scripts/setup_ios.py", PRETENDER.encode())
    put(folder / ".venv/Scripts/python.exe", (ROOT / ".venv/Scripts/python.exe").read_bytes())
    put(folder / ".venv/pyvenv.cfg", (ROOT / ".venv/pyvenv.cfg").read_bytes())
    return folder


def compare_system_files(out, probe, env):
    """Studio 和准备脚本各写了一份判断，两边对同一个目录要得出同样的结论。"""
    def damage(name, content=None):
        def apply(system, _runner):
            (system / name).unlink() if content is None else (system / name).write_bytes(content)
        return apply

    cases = {
        "没有目录": (None, []),
        "有记录，齐全": (True, []),
        "有记录，大小不对": (True, [damage("rootfs.tar", b"short!!")]),
        "有记录，缺分片": (True, [damage(CACHE + ".02")]),
        "记录读不懂": (True, [damage(setup_ios.RECORD, b"{")]),
        "没有记录，齐全": (False, []),
        "没有记录，缺分片": (False, [damage(CACHE + ".01")]),
        "没有记录，缺主缓存": (False, [damage(CACHE)]),
        "只缺内核查询表": (True, [lambda _system, runner: (runner / "sysctl-21D61.tsv").unlink()]),
        "旧版系统没有内核查询表": (True, [lambda system, runner: (runner / "sysctl-21D61.tsv").unlink(),
                                          damage("runner/sysctl-21D61.tsv")]),
        "等长损坏": (True, [lambda _, runner: (runner / "sysctl-21D61.tsv").write_bytes(bytes(73245))]),
        "查询表两份都坏": (False, [lambda _, runner: (runner / "sysctl-21D61.tsv").write_bytes(b"x"),
                                    damage("runner/sysctl-21D61.tsv", bytes(73245))]),
        "只缺小文件": (True, [lambda _system, runner: (runner / "cryptex.trustcache").unlink()]),
        "小文件也没有副本": (True, [lambda system, runner: (runner / "DeviceTree.d84ap").unlink(), damage("runner/DeviceTree.d84ap")]),
    }
    for index, (name, (recorded, damages)) in enumerate(cases.items()):
        space = setup_ios.Workspace(out / "states" / str(index))
        space.runner.mkdir(parents=True)
        if recorded is not None:
            system_files(space.system, recorded)
            setup_ios.place_beside(space.system, space.runner)
        for apply in damages:
            apply(space.system, space.runner)
        beside = [file for file in setup_ios.BESIDE if not (space.runner / file).is_file()]
        table = setup_ios.firmware_sysctls.FILENAME
        if table not in beside and not setup_ios.valid_catalogue(space.runner / table):
            beside.append(table)
        got = json.loads(subprocess.run([probe, "--system-files", space.root], env=env, capture_output=True, check=True,
                                        creationflags=subprocess.CREATE_NO_WINDOW).stdout)
        if recorded is None:
            assert got["state"] == 1 and not got["missing"], (name, got)
            continue
        expected = setup_ios.missing(space.system)
        assert sorted(expected + beside) == got["missing"], (name, expected, beside, got)
        assert got["state"] == (2 if expected or beside else 0), (name, got)
        needs = not expected and beside == [table] and not setup_ios.valid_catalogue(space.system / "runner" / table)
        assert got["needsCatalogue"] == needs, (name, got)
        restorable = not needs and not expected and beside and all((space.system / "runner" / file).is_file() for file in beside)
        assert got["restorable"] == bool(restorable) and got["recorded"] == recorded, (name, got)
    print(f"系统文件：{len(cases)} 种情况和准备脚本的判断一致", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--probe", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True, help="新目录")
    parser.add_argument("--shots", action="store_true", help="另存每一处的截图")
    options = parser.parse_args()
    probe, out = options.probe.resolve(strict=True), options.out.absolute()
    out.mkdir()
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith(("QT_", "IPA_", "PYTHON"))}
    (out / "tmp").mkdir()
    env |= {"QT_QPA_PLATFORM": "offscreen", "QT_PLUGIN_PATH": str(QT / "plugins"), "TEMP": str(out / "tmp"), "TMP": str(out / "tmp"),
            "PATH": str(QT / "bin") + os.pathsep + env["PATH"]}
    arguments = [probe, library(out / "library", probe)]
    if options.shots:
        fonts, shots = out / "fonts", out / "shots"
        fonts.mkdir()
        shots.mkdir()
        for name in ("msyh.ttc", "msyhbd.ttc", "segoeui.ttf"):  # Qt 离屏时只认 .ttf 后缀，内容是什么都读得懂
            shutil.copyfile(Path(os.environ["SystemRoot"]) / "Fonts" / name, (fonts / name).with_suffix(".ttf"))
        env["QT_QPA_FONTDIR"] = str(fonts)
        arguments.append(shots)
    compare_system_files(out, probe, env)
    system_files(out / "system")
    (out / "packages").mkdir()
    for name, version, pieces in (("Alpha", "1.0", 3), ("Alpha", "2.0", 4), ("Beta", "1.0", 2), ("One", "1.0", 1),
                                  ("Two", "1.0", 1), ("Four", "1.0", 1), ("Five", "1.0", 1)):
        package(out / "packages" / (f"{name}-{version}.ipa" if name == "Alpha" else f"{name}.ipa"), name, version, pieces)
    package(out / "packages/Three.ipa", "Three", pieces=3000, size=13_000)  # 文件多，装得久，来得及中途取消
    package(out / "packages/Delta.ipa", "Delta")
    package(out / "packages/Gamma.ipa", "Gamma", content=program(0))
    package(out / "packages/Locked.ipa", "Locked", content=program(1))
    package(out / "packages/LockedFat.ipa", "LockedFat", content=program(1, fat=True))
    log = out / "run.log"
    with log.open("wb") as stream:
        code = subprocess.run(arguments, cwd=out, env=env, stdin=subprocess.DEVNULL, stdout=stream, stderr=subprocess.STDOUT,
                              creationflags=subprocess.CREATE_NO_WINDOW, timeout=900).returncode
    print(log.read_text(encoding="utf-8", errors="replace"))
    return code


if __name__ == "__main__":
    raise SystemExit(main())
