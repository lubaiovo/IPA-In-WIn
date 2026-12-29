"""The microphone: who is asked, what is opened, and what the user sees of it.

--build-only (from an x64 developer shell, after the Release runner) and --run-only separate the two halves.
Never opens a recording endpoint of the PC: the runner makes a tone in its place (--microphone-tone), and an
answer that no user has given does not open the real one.
"""
import argparse
import ctypes
from ctypes import wintypes
import json
import os
from pathlib import Path
import plistlib
import re
import shutil
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / "scripts"), str(ROOT / "tests")]
WORK = ROOT / ".build/capture-test"
APP = WORK / "NativeCapture.app"
FAKE = WORK / "audio-input-fake.exe"
CASES = {
    # options, whether the App may listen, and what the log says of the answer
    "off": ([], False, None),
    "denied": (["--microphone-tone", "--alert-answers", "1"], False, "not allowed"),
    "nobody": (["--microphone-tone"], False, "no answer that allows it"),
    "scripted": (["--microphone", "--alert-answers", "0"], False, "no answer that allows it"),
    "allowed": (["--microphone-tone", "--alert-answers", "0"], True, "allowed"),
    "closing": (["--microphone-tone", "--alert-answers", "0", "--diag-env", "CAPTURE_HOLD=1"], True, "allowed"),
}
DUPLEX = ("modes", "rio", "rio-pull", "next", "late", "vpio", "vpio-pull", "engine", "echo", "call", "tap", "route", "events")
# The same units for an App that may not listen: everything succeeds and it gets silence, as on a device.
# -denied: its user says no. -off: nobody is asked, as without --microphone (here because the App states no purpose, so
# that the test clock still stands in for the speaker of the PC).
SILENT = tuple(case + answer for case in ("late", "vpio", "echo", "tap") for answer in ("-denied", "-off"))
ENGINES = ("engine", "echo", "call", "tap")


def check_duplex(case, out, report):
    """Check actual callbacks and the muted speaker, not just successful setters."""
    silent = case in SILENT
    if silent:
        case = case.split("-")[0]
    sessions = re.findall(r"^session mode=(\w+) opts=(\d+) req=\S+ ok=1 code=0 actual=(\w+)/(\d+)/([\d.]+)/([\d.]+)", out, re.M)
    if "duplex done" not in out or f"permission record={'denied' if silent else 'allowed'}" not in out or not sessions:
        return "incomplete probe or no session"
    if case == "modes":
        want = {("AVAudioSessionMode" + mode, str(opt)) for mode in ("Default", "VoiceChat", "VideoChat", "GameChat")
                for opt in (0, 1, 8, 9)}
        got = {(m, o) for m, o, actual, opts, hz, ms in sessions
               if actual == m and int(opts) & int(o) == int(o) and float(hz) > 0 and float(ms) > 0}
        return None if got == want else f"missing modes {sorted(want - got)}"
    # Anywhere in a line: the services write to the same log.
    rows = [dict(re.findall(r"(\w+)=(\S+)", line)) for line in re.findall(r"(?:duplex kind=|engine duplex ok=).*", out)]
    if case in ("rio", "next"):
        want = {f"{rate}/{channels}/{ms}" for rate in (48000, 44100, 16000) for channels in (1, 2) for ms in (5, 10, 20)}
        if {r["req"] for r in rows} != want:
            return "incomplete RemoteIO matrix"
    elif len(rows) != 1:
        return "missing result"
    if case in ("engine", "echo", "call") and "processing ok=1 code=0 enabled=1" not in out:
        return "voice processing not enabled"
    for row in rows:
        if case in ENGINES:
            if row["ok"] != "1" or row["code"] != "0":
                return f"engine failed {row}"
        else:
            rate = row["req"].split("/")[0]
            if row["status"] != "0" or row["render"] != "0" or row["rate"] != f"{rate}/{rate}":
                return f"unit failed {row}"
            if case == "vpio" and row["bypass"] != "0":
                return "voice processing bypassed"
        for direction in ("in", "out"):
            calls, frames, _ = row[direction].split("/")
            if int(calls) < 3 or int(frames) < 1000:
                return f"insufficient audio {row}"
        if silent:
            if row["audible"] != "0" or re.search(r"^\[microphone\] (?!not allowed$)", out, re.M):
                return f"sound without permission {row}"
        elif int(row["audible"]) < 500 or not 990 <= float(row["hz"]) <= 1010:
            return f"missing tone {row}"
        if case != "route" and (row["bad"] != "0/0" or row["gap"].split("/")[1] != "0"):
            return f"timestamps or output discontinuity {row}"
    if case == "route" and ("pause callbacks=0" not in out or
                            "switch recording playback=0 code=561017449" not in out or "switch stopped playback=1 code=0" not in out):
        return "pause or category switch failed"
    if case == "late" and not re.search(r"^late notified=[1-9]\d* changed=[1-9]\d* stranger=0 initialized=-10849$", out, re.M):
        return "settings from before the input was enabled are lost"
    if case in ENGINES and "running=1" not in out:
        return "the engine has stopped"
    if silent and case in ENGINES: # they play what they hear
        return None
    speaker = next((d for d in report["audio_devices"] if d["uid"] == "Speaker"), None)
    if not speaker or not speaker["non_silent_frames"] or speaker["host_dropped_frames"]:
        return f"no output or drops at speaker {speaker}"
    if case != "route" and (speaker["discontinuities"] or speaker["host_empty_queue_refills"]):
        return f"speaker discontinuity {speaker}"
    return None


def build(sample_only):
    from build_native_dyld_sample import build_system_sample
    build_system_sample(APP.stem, "capture_probe.m", str(ROOT / "samples/native/capture_duplex.m"),
                        "-O2", "-framework", "Foundation", "-framework", "AVFoundation",
                        "-framework", "AudioToolbox", "-framework", "CoreFoundation", "-framework", "UIKit",
                        "-framework", "CoreGraphics", "-fobjc-arc", "-fblocks", output_dir=WORK)
    info = APP / "Info.plist"
    info.write_bytes(plistlib.dumps(dict(plistlib.loads(info.read_bytes()), NSMicrophoneUsageDescription="Input probe",
                                       NSCameraUsageDescription="Device discovery probe", UIDeviceFamily=[1, 2],
                                       UILaunchScreen={}, UISupportedInterfaceOrientations=[
                                           "UIInterfaceOrientationPortrait", "UIInterfaceOrientationLandscapeRight"])))
    if sample_only:
        return
    # Reuse the runner's driver, guest VM and host clock. Deliberately
    # exclude audio_input.cpp so only the injected source can be opened.
    objects = ROOT / ".build/native/Release/CMakeFiles/ipa-runner.dir/src"
    modules = ("ioaudio2", "audio_output", "surface_memory", "guest_memory", "file_page", "commpage", "cf_plist")
    subprocess.run(["cl", "/nologo", "/EHsc", "/std:c++20", "/MD", "/O2", "/DNOMINMAX", "/I", ROOT / "native/src",
                    ROOT / "tests/audio_input_fake.cpp", "/Fe" + str(FAKE), "/link", "/OPT:REF",
                    *(objects / f"{name}.cpp.obj" for name in modules), "onecore.lib", "winmm.lib", "ole32.lib",
                    "avrt.lib"], cwd=WORK, check=True)


def titles(process, user):
    """The words of the runner's window as they change. Its messages are not needed for that."""
    seen = []
    kind = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)

    def look(window, _):
        owner = wintypes.DWORD()
        user.GetWindowThreadProcessId(wintypes.HWND(window), ctypes.byref(owner))
        if owner.value == process.pid:
            name, words = ctypes.create_unicode_buffer(64), ctypes.create_unicode_buffer(256)
            user.GetClassNameW(wintypes.HWND(window), name, 64)
            user.GetWindowTextW(wintypes.HWND(window), words, 256)
            if name.value.startswith("IPA") and words.value and (not seen or seen[-1] != words.value):
                seen.append(words.value)
        return True
    look = kind(look)
    while process.poll() is None:
        user.EnumWindows(look, 0)
        time.sleep(.02)
    return seen


def close_window(process, log, events=False):
    """The window says so while the App records, and closing it ends the recording."""
    from types import SimpleNamespace
    from verify_launch_window import paint, screenshot, show_outside
    from verify_window_keyboard import Window

    def text():
        return log.read_bytes().decode("utf8", "replace").replace("\r", "")

    def until(true, what):
        end = time.monotonic() + 60
        while not true():
            if process.poll() is not None or time.monotonic() > end:
                raise SystemExit(f"closing: {what}\n{text()[-2500:]}")
            time.sleep(.05)
    def recording():
        data = text()
        return data.count("[microphone] on") > data.count("[microphone] off")

    marker = "events holding=1" if events else "holding 1"
    until(lambda: (marker in text() and recording()) or "events failed" in text() or "events holding=0" in text(),
          "nothing is recorded")
    window = Window(process, log, time.monotonic() + 30)
    if events:
        data = text()
        print(*re.findall(r"^(?:events |\[microphone\]).*", data, re.M), sep="\n", flush=True)
        level = re.search(r"events resume=1 level=(-?[0-9.]+)", data)
        passed = (marker in data and "events pause=1 stable=1" in data and level and float(level[1]) >= -40 and
                  "events recording playback=0 code=561017449" in data and "events stopped playback=1 code=0" in data)
        # Only this runner's hidden frame. WM_POWERBROADCAST, PBT_APMSUSPEND
        # and PBT_APMRESUMEAUTOMATIC (winuser.h), followed by scene close.
        window.post(window.frame, 0x218, 4, 0)
        until(lambda: not recording(), "still recording while suspended")
        window.post(window.frame, 0x218, 18, 0)
        if marker in data:
            until(recording, "no new endpoint after wake")
        window.post(window.frame, 0x10, 0, 0)
        if process.wait(timeout=30) or recording() or "events background" not in text():
            return f"events: background or close failed, see {log}"
        if not passed:
            return f"events: background OK but recording transition failed, see {log}"
        print("OK events", flush=True)
        return
    show_outside(window)
    time.sleep(.5)
    area = wintypes.RECT()
    window.user.GetClientRect(wintypes.HWND(window.frame), ctypes.byref(area))
    whole = SimpleNamespace(user=window.user, picture=window.frame, width=area.right, height=area.bottom)
    pixels = paint(whole)
    screenshot(WORK / "recording.png", whole, pixels)
    red = sum(pixels[i:i + 3] == b"\x22\x28\xd0" for i in range(0, area.right * 30 * 4, 4))
    if red < 200:
        raise SystemExit(f"closing: the title bar has no sign ({red} pixels), see recording.png")
    window.post(window.frame, 0x10, 0, 0)  # WM_CLOSE
    if process.wait(timeout=30):
        raise SystemExit(f"closing: the runner ended with {process.returncode}\n{text()[-2500:]}")
    lines = re.findall(r"^\[microphone\] (\w+)", text(), re.M)
    if lines[-1] != "off" or lines.count("on") != lines.count("off"):
        raise SystemExit(f"closing: the microphone was {lines}")
    print("OK closing", flush=True)


def run(args, case):
    duplex = case in DUPLEX + SILENT
    options, allowed, said = CASES["denied" if case in SILENT else "allowed" if duplex else case]
    with tempfile.TemporaryDirectory(dir=WORK, ignore_cleanup_errors=True) as folder:
        folder = Path(folder)
        settings = folder / "display.json"
        settings.write_text(json.dumps({"profile": "ipad", "orientation": "landscape", "refresh_hz": 240} if args.ipad else
                                       {"profile": "iphone13", "orientation": "portrait"}))
        log = WORK / (case + ".log")
        report = folder / "audio.json"
        app = APP
        if duplex:
            options = [*options, "--diag-env", "CAPTURE_DUPLEX=" + (case.split("-")[0] if case in SILENT else case), "--report", report]
        if case.endswith("-off"):
            app = folder / APP.name
            shutil.copytree(APP, app)
            info = plistlib.loads((app / "Info.plist").read_bytes())
            del info["NSMicrophoneUsageDescription"]
            (app / "Info.plist").write_bytes(plistlib.dumps(info))
        with log.open("wb") as output:
            process = subprocess.Popen([str(v) for v in (
                args.runner, args.scene_host, "--client-app", app, "--launchd-service", "com.apple.frontboard.systemappservices",
                "--dyld-start", "--dyld-cache", args.cache, "--shim", args.shim, "--static-trust-cache", args.static_trust_cache,
                "--cryptex-trust-cache", args.cryptex_trust_cache, "--display-settings", settings, "--device-state", folder / "state",
                "--hidden-window", "--mute-audio", "--fast-faults", "--host-cache", WORK / "host-cache",
                "--exec-timeout-ms", 90000, *options, "--", "dev.ipaworkbench.native.nativecapture")],
                stdout=output, stderr=subprocess.STDOUT, creationflags=subprocess.CREATE_NO_WINDOW,
                env=dict(os.environ, IPA_D3D12_WARP="1") if duplex else None)
        try:
            if case in ("closing", "events"):
                return close_window(process, log, case == "events")
            seen = titles(process, ctypes.WinDLL("user32", use_last_error=True))
        finally:
            if process.poll() is None:
                process.kill()
            process.wait()
        out = log.read_bytes().decode("utf8", "replace").replace("\r", "")
        if duplex:
            print(f"== {case}", *re.findall(r"^(?:session mode|duplex|processing|engine |late|pause|switch).*", out, re.M),
                  sep="\n", flush=True)
            if process.returncode or not report.exists():
                return f"{case}: runner failed ({process.returncode}), see {log}"
            result = json.loads(report.read_bytes())
            print("HAL", result.get("audio_devices"), flush=True)
            problem = check_duplex(case, out, result)
            if problem:
                return f"{case}: {problem}, see {log}"
            print("OK", case, flush=True)
            return
    words = re.findall(r"^(?:status|permission|category|active|engine|queue|recorder|playback|\[microphone\]).*", out, re.M)
    print(f"== {case}", *words, "titles " + " | ".join(seen), sep="\n", flush=True)

    def check(true, what):
        if not true:
            raise SystemExit(f"{case}: {what}\n{out[-2500:]}")
    check(process.returncode == 0 and "capture done" in out, f"the probe failed ({process.returncode})")
    check("session present=1 " in out, "no audio session")
    for name in ("record", "audio", "video"):
        answer = re.search(rf"permission {name}=(\w+) ms=([0-9.]+)", out)
        check(answer and float(answer[2]) < 5000, f"no answer for {name}")
        check(answer[1] == ("allowed" if allowed and name != "video" else "denied"), f"{name} is {answer[1]}")
    lines = re.findall(r"^\[microphone\] (.*)", out, re.M)
    marked = [title for title in seen if title.startswith("\u25cf")]
    if said is None:
        check(not lines, "the microphone is there without the option")
    else:
        check(lines[:1] == [said] and lines.count(said) == 1, "the user was not asked once")
    # Also without a microphone, as on a device: whether the App may listen is not the matter of its session.
    check(re.search(r"^category ok=1 error=0 is=AVAudioSessionCategoryPlayAndRecord", out, re.M), "no category to record in")
    if allowed:
        audible = re.search(r"queue stop=0 callbacks=(\d+) audible=(\d+)", out)
        check(audible and int(audible[1]) >= 8 and int(audible[2]) > 1000, "the queue did not record the tone")
        level = re.search(r"recorder ok=1 error=0 level=(-?[\d.]+) frames=(\d+)", out)
        check(level and -25 < float(level[1]) < -10 and int(level[2]) > 30000, "the recorder did not record the tone")
        states = [line.split()[0] for line in lines[1:]]
        check(states and states == ["on", "off"] * (len(states) // 2), f"the microphone was {states}")
        check(marked and not seen[-1].startswith("\u25cf"), "the window did not say so while it was on")
    else:
        check(not marked and not any(line.startswith(("on", "off", "Windows")) for line in lines), "something was opened")
        audible = re.search(r"queue stop=.* audible=(\d+)", out)
        check(not audible or audible[1] == "0", "sound without permission")
    print("OK", case, flush=True)


def main():
    parser = argparse.ArgumentParser()
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--build-only", action="store_true")
    mode.add_argument("--run-only", action="store_true")
    parser.add_argument("--sample-only", action="store_true", help="without the test of the device, which needs cl")
    parser.add_argument("--runner", type=Path, default=ROOT / ".build/native/Release/ipa-runner.exe")
    parser.add_argument("--cache", type=Path, default=ROOT / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e")
    parser.add_argument("--shim", type=Path, default=ROOT / ".build/native-guest/IPAShim.dylib")
    parser.add_argument("--scene-host", type=Path, default=ROOT / ".build/native-guest/SceneHost.app")
    parser.add_argument("--static-trust-cache", type=Path, default=ROOT / ".build/references/kernel-21D61/StaticTrustCache.img4")
    parser.add_argument("--cryptex-trust-cache", type=Path, default=ROOT / ".build/compatibility/restore-21D61/087-41301-059.dmg.trustcache")
    parser.add_argument("--ipad", action="store_true", help="in landscape at 240 Hz")
    parser.add_argument("--cases", nargs="+", choices=[*CASES, *DUPLEX, *SILENT], default=list(CASES),
                        help="also available: modes rio late vpio engine echo tap route events, some with -denied or -off, "
                             "and next for the second RemoteIO component")
    args = parser.parse_args()
    WORK.mkdir(parents=True, exist_ok=True)
    if not args.run_only:
        build(args.sample_only)
    if not args.build_only:
        if not args.sample_only:
            subprocess.run([FAKE], check=True, timeout=60)
        failures = [problem for case in args.cases if (problem := run(args, case))]
        if failures:
            raise SystemExit("\n".join(failures))


if __name__ == "__main__":
    main()
