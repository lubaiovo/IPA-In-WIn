"""What an App learns about the device it is on: links, the battery and the place, and that no request stays unanswered."""
import ctypes
import json
import plistlib
import re
import subprocess
import sys
import tempfile
from pathlib import Path

NAME = "dev.ipaworkbench.native.nativepermissionrequests"
FRAMEWORKS = ("UIKit Foundation CoreGraphics AVFoundation AppTrackingTransparency AuthenticationServices Contacts CoreBluetooth CoreLocation "
              "CoreMotion CoreTelephony EventKit LocalAuthentication Photos PhotosUI Speech StoreKit UserNotifications").split()
USES = ("NSUserTracking NSLocationWhenInUse NSCamera NSMicrophone NSPhotoLibrary NSPhotoLibraryAdd NSContacts NSCalendars NSSpeechRecognition "
        "NSBluetoothAlways NSFaceID NSMotion").split()
# Opened on the PC, and what the log may keep of them. Nothing else opens.
LINKS = {"https://user@example.com/a?b=c": "https://example.com", "mailto:someone@example.com": "mailto:", "itms-apps://itunes.apple.com/app/id1": "https://itunes.apple.com"}
PLACE = {"latitude": -33.86, "longitude": 151.2}


def battery():
    """(UIDevice.batteryState, level) as 21D61 says it: in steps of five percent."""
    class Status(ctypes.Structure):
        _fields_ = [("plugged", ctypes.c_ubyte), ("flags", ctypes.c_ubyte), ("percent", ctypes.c_ubyte), ("saver", ctypes.c_ubyte),
                    ("left", ctypes.c_uint32), ("full", ctypes.c_uint32)]
    now = Status()
    assert ctypes.windll.kernel32.GetSystemPowerStatus(ctypes.byref(now))
    if now.flags == 255 or now.flags & 128 or now.percent > 100:
        return {(3, 1.0)}
    level = (now.percent + 2) // 5 * 5 / 100
    return {(1, level)} if now.plugged != 1 else {(3 if now.percent == 100 else 2, level), (3, level)}


def verify(runner, scene, app, cache, shim, log):
    result = {}
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp, Path(log).open("wb") as every:
        for name, place in (("nowhere", {}), ("somewhere", {"location": PLACE})):
            settings = Path(tmp) / f"{name}.json"
            settings.write_text(json.dumps({"profile": "iphone13", "languages": ["en"], "region": "US"} | place), encoding="utf8")
            before = battery()
            run = subprocess.run([str(v) for v in (
                runner, scene, "--client-app", app, "--dyld-cache", cache, "--dyld-start", "--launchd-service",
                "com.apple.frontboard.systemappservices", "--shim", shim, "--hidden-window", "--mute-audio", "--device-state", Path(tmp) / "device",
                "--display-settings", settings, "--exec-timeout-ms", 120000, "--", NAME)],
                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, creationflags=0x08000000)
            every.write(run.stdout)
            text = run.stdout.decode("utf8", "replace").replace("\r\n", "\n")
            said = dict(re.findall(r"^([a-z][^\n]*?): ([^\n]*), \d+ ms$", text, re.M))
            took = {what: int(ms) for what, ms in re.findall(r"^([a-z][^\n]*?): [^\n]*, (\d+) ms$", text, re.M)}
            state, level = re.search(r"^battery state (\d) level ([\d.]+)$", text, re.M).groups()
            updates, after = map(int, re.search(r"^location updates (\d+), after stop (\d+)$", text, re.M).groups())
            got = result[name] = {"exit": run.returncode, "answers": said, "slowest": max(took.values()), "battery": [int(state), float(level)],
                                  "links": re.findall(r"^\[link\] opened on the PC: (\S+)", text, re.M), "updates": [updates, after],
                                  "services": re.search(r"^location services .*$", text, re.M)[0]}
            assert run.returncode == 0 and "requests finished" in text, got
            assert not [what for what, how in said.items() if "no callback" in how] and max(took.values()) < 3000, got
            assert "can open https 1, weixin 0" in text and got["links"] == list(LINKS.values()), got
            assert {what: how for what, how in said.items() if what.startswith("open ")} == {
                "open " + link: f"opened {int(link in LINKS)}" for link in ("weixin://dl", *LINKS, "https:nohost", "app-settings:", "tel:10086")}, got
            assert (int(state), float(level)) in before | battery(), (got, before)
            if place:
                assert said["location delegate"] == "authorization 4" and got["services"] == "location services 1, precise 1, last 1", got
                assert said["location once"].startswith("-33.8600 151.2000 within 10 m") and said["location once"].endswith("simulated 1, new 1"), got
                assert 2 <= updates <= 4 and after == 0, got
            else:
                assert said["location delegate"] == "authorization 2" and got["services"] == "location services 1, precise 1, last 0", got
                assert said["location once"] == "kCLErrorDomain 1" and [updates, after] == [0, 0], got
    return result


def build(output_dir=None):
    root = Path(__file__).resolve().parents[1]
    sys.path[:0] = [str(root / "scripts")]
    from build_native_dyld_sample import build_system_sample, entitle
    app = build_system_sample("NativePermissionRequests", "permission_requests.m", *(part for name in FRAMEWORKS for part in ("-framework", name)),
                              "-lobjc", "-fobjc-arc", **({"output_dir": output_dir} if output_dir else {}))
    info = app / "Info.plist"
    info.write_bytes(plistlib.dumps(plistlib.loads(info.read_bytes()) | {use + "UsageDescription": "sample" for use in USES}
                                    | {"LSApplicationQueriesSchemes": ["weixin"]}))
    return entitle(app, NAME)


if __name__ == "__main__":
    import argparse
    root = Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", type=Path, required=True)
    parser.add_argument("--shim", type=Path, required=True)
    parser.add_argument("--scene", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True, help="a new folder")
    args = parser.parse_args()
    args.out.mkdir(parents=True)
    print(json.dumps(verify(args.runner, args.scene, build(args.out.resolve()), root / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e",
                            args.shim, args.out / "run.log"), ensure_ascii=False, indent=1))
