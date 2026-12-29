"""设置文件里的语言、地区、时间和外观，应用读到的是不是这些值；两个应用能不能同时运行。

    python tests/verify_region_settings.py --runner EXE --shim DYLIB [--scene SceneHost.app] [--cache 缓存] [--out 目录]

样例是 samples/native/region_settings.m，只用公开接口读取，每行一项。没有这些键的设置文件保持系统
原来的默认值，所以旧设置文件和不带设置的启动不会变。
"""
import argparse
import json
import plistlib
import re
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
IDENTIFIER = "dev.ipaworkbench.native.nativeregion"

# 每组：设置 -> 应必须读到的值
CASES = {
    "default": ({}, dict(
        languages="en-001", bundle="en", locale="en_001", zone="GMT", offset="0", calendar="gregorian", hours="h a",
        style="1/1", textSize="UICTContentSizeCategoryL", bold="0", reduceMotion="0", contrast="0", direction="0")),
    "china": (dict(languages=["zh-Hans", "en"], region="CN", time_zone="Asia/Shanghai", clock="24", text_size="XL",
                   bold_text=True, increase_contrast=True, reduce_motion=True, interface_style="dark"), dict(
        languages="zh-Hans-CN,en-CN", bundle="zh-Hans", locale="zh_CN", country="CN", currency="CNY", metric="1",
        zone="Asia/Shanghai", localZone="Asia/Shanghai", offset="28800", libc="2023-11-15 06:13:20 CST", hours="H时",
        date="2023年11月15日 06:13", system="取消", style="2/2", textSize="UICTContentSizeCategoryXL", bodyFont="19.0",
        bold="1", reduceMotion="1", contrast="1")),
    "newyork": (dict(languages=["ar"], region="US", time_zone="America/New_York", clock="12", temperature="fahrenheit",
                     measurement="us", first_weekday=2, calendar="buddhist"), dict(
        languages="ar-US", bundle="ar", locale="ar_US@calendar=buddhist", currency="USD", metric="0", measurement="U.S.",
        calendar="buddhist", firstWeekday="2", zone="America/New_York", offset="-18000",
        libc="2023-11-14 17:13:20 EST", hours="h a", direction="1", style="1/1")),
    # 文字和地区不同的写法：台湾繁体不写文字，香港的简体要写；语言自己带地区时不再加
    "taiwan": (dict(languages=["zh-Hant"], region="TW", time_zone="Asia/Taipei"), dict(
        languages="zh-Hant-TW", bundle="zh-Hant", locale="zh_TW", currency="TWD", zone="Asia/Taipei")),
    "hongkong": (dict(languages=["zh-Hans", "en-GB"], region="HK", time_zone="Asia/Hong_Kong", measurement="uk"), dict(
        languages="zh-Hans-HK,en-GB", bundle="zh-Hans", locale="zh-Hans_HK", currency="HKD", metric="1")),
}
REJECTED = {
    "zone": (dict(time_zone="Asia/Atlantis"), "the system has no time zone Asia/Atlantis"),
    "path": (dict(time_zone="../../etc/passwd"), "invalid device setting: time_zone"),
    "language": (dict(languages=["zh Hans"]), "invalid device setting: languages"),
    "size": (dict(text_size="huge"), "invalid device setting: text_size"),
}


def build():
    sys.path.insert(0, str(ROOT / "scripts"))
    from build_native_dyld_sample import build_system_sample
    app = build_system_sample("NativeRegion", "region_settings.m", "-framework", "UIKit", "-framework", "Foundation", "-fobjc-arc")
    plist = app / "Info.plist"
    info = plistlib.loads(plist.read_bytes())
    info.update(CFBundleDevelopmentRegion="en", CFBundleLocalizations=["en", "zh-Hans", "zh-Hant", "ar"], UIDeviceFamily=[1, 2])
    plist.write_bytes(plistlib.dumps(info))
    return app


def values(log):
    text = log.read_text(encoding="utf8", errors="replace").replace("\u202f", " ").replace("\xa0", " ")  # ICU 的窄空格
    return dict(re.findall(r"^(\w+)=(.*?)\r?$", text, re.M))


def verify(runner, scene, app, cache, shim, out):
    """返回 [(名字, 通过, 说明)]。"""
    out = Path(out)
    out.mkdir(parents=True, exist_ok=True)
    rows = []

    def start(name, settings, device, app=app, identifier=IDENTIFIER, stay=0):
        file = out / f"{name}.settings.json"
        file.write_text(json.dumps(settings), encoding="utf8")
        command = [runner, scene, "--client-app", app, "--dyld-cache", cache, "--dyld-start", "--launchd-service",
                   "com.apple.frontboard.systemappservices", "--shim", shim, "--hidden-window", "--mute-audio", "--device-state",
                   device, "--display-settings", file, "--exec-timeout-ms", 60000, "--diag-env", f"REGION_STAY_SECONDS={stay}",
                   "--", identifier]
        log = out / f"{name}.log"
        return log, subprocess.Popen([str(v) for v in command], stdin=subprocess.DEVNULL, stdout=log.open("wb"),
                                     stderr=subprocess.STDOUT, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))

    with tempfile.TemporaryDirectory(prefix="ipa-region-") as temporary:
        # 同一份设备数据，依次换设置：上一次的设置不能留到下一次，所以最后再跑一次默认的
        device = Path(temporary) / "device"
        for name, (settings, expected) in [*CASES.items(), ("default-again", CASES["default"])]:
            log, process = start(name, settings, device)
            code = process.wait(90)
            got = values(log)
            wrong = {key: (got.get(key), value) for key, value in expected.items() if got.get(key) != value}
            rows.append((name, code == 0 and "zones" in got and not wrong, f"exit={code} 读到/应为={wrong}"))
        for name, (settings, message) in REJECTED.items():
            log, process = start("reject-" + name, settings, device)
            code = process.wait(90)
            rows.append(("reject-" + name, code not in (0, None) and message in log.read_text(encoding="utf8", errors="replace"),
                         f"exit={code}"))

        # 两个应用共用一份设备数据，同时在前台；第三次是同一个应用再开一次，仍要被它自己的存档锁挡住
        other = Path(temporary) / "Other.app"
        other.mkdir()
        for file in Path(app).iterdir():
            if file.is_file():
                (other / file.name).write_bytes(file.read_bytes())
        info = plistlib.loads((other / "Info.plist").read_bytes())
        info["CFBundleIdentifier"] = "dev.ipaworkbench.native.nativeregion2"
        (other / "Info.plist").write_bytes(plistlib.dumps(info))
        first_log, first = start("together-1", CASES["china"][0], device, stay=25)
        deadline = time.monotonic() + 60
        while b"\ndone" not in first_log.read_bytes() and first.poll() is None and time.monotonic() < deadline:
            time.sleep(0.05)
        second_log, second = start("together-2", CASES["taiwan"][0], device, other, info["CFBundleIdentifier"])
        second_code = second.wait(90)
        again_log, again = start("together-same", {}, device)
        again_code = again.wait(90)
        alive = first.poll() is None
        first_code = first.wait(90)
        rows.append(("two-apps", alive and first_code == second_code == 0 and values(second_log).get("locale") == "zh_TW",
                     f"first alive={alive} exits={first_code},{second_code}"))
        rows.append(("same-app-twice", again_code == 3 and b"database is locked" in again_log.read_bytes(), f"exit={again_code}"))
    return rows


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf8", line_buffering=True)
    build_dir = ROOT / ".build"
    parser = argparse.ArgumentParser()
    parser.add_argument("--runner", type=Path, required=True)
    parser.add_argument("--shim", type=Path, required=True)
    parser.add_argument("--scene", type=Path, default=build_dir / "native-tests/kernel/SceneHost.app")
    parser.add_argument("--cache", type=Path, default=build_dir / "dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e")
    parser.add_argument("--out", type=Path, default=build_dir / "reports/region-settings")
    args = parser.parse_args()
    results = verify(args.runner.resolve(), args.scene.resolve(), build(), args.cache, args.shim.resolve(), args.out)
    for name, passed, detail in results:
        print("通过" if passed else "失败", name, "" if passed else detail)
    raise SystemExit(0 if all(passed for _, passed, _ in results) else 1)
