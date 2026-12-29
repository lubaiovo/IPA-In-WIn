"""Exercise the GameController service through a hidden window, without hardware."""
import argparse
import ctypes
from ctypes import wintypes
from pathlib import Path
import re
import os
import subprocess
import sys
import tempfile
import time

from verify_text_input import find_picture


def build():
    sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
    from build_native_dyld_sample import build_system_sample
    return build_system_sample("NativeGamepad", "gamepad.m", "-fobjc-arc", "-framework", "Foundation",
                               "-framework", "UIKit", "-framework", "GameController", "-framework", "CoreHaptics")


def verify(args):
    app = args.app or build()
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp, args.log.open("wb") as output:
        options = ["--no-gamepad"] if args.mode == "disabled" else []
        env = dict(os.environ, IPA_TEST_GAMEPADS={"hotplug": "", "haptics": "2"}.get(args.mode, "1234"))
        for name in ("static_trust_cache", "cryptex_trust_cache"):
            if path := getattr(args, name):
                options.extend(["--" + name.replace("_", "-"), path])
        process = subprocess.Popen([str(v) for v in (
            args.runner, args.scene, "--client-app", app, "--dyld-cache", args.cache, "--dyld-start",
            "--launchd-service", "com.apple.frontboard.systemappservices", "--shim", args.shim,
            "--hidden-window", "--mute-audio", "--fast-faults", "--host-cache", args.host_cache,
            "--device-state", Path(tmp) / "device", "--exec-timeout-ms", 90000, *options,
            "--", "dev.ipaworkbench.native.nativegamepad")],
            env=env, stdout=output, stderr=subprocess.STDOUT, creationflags=subprocess.CREATE_NO_WINDOW)
        try:
            deadline = time.monotonic() + 90
            seen = 0

            def wait(*messages, seconds=12):
                nonlocal seen
                end = min(time.monotonic() + seconds, deadline)
                while True:
                    text = args.log.read_bytes().decode("utf8", "replace").replace("\r\n", "\n")
                    # Returning from the negative side can yield signed zero.
                    hits = [re.compile("^gamepad " + re.escape(msg).replace(r"\ 0\.000", r"\ -?0\.000") + "$",
                                       re.M).search(text, seen) for msg in messages]
                    if all(hits):
                        seen = max(hit.end() for hit in hits)
                        print(*messages)
                        return text
                    if time.monotonic() > end or process.poll() is not None:
                        raise RuntimeError(f"missing {messages}, exit={process.poll()}\n{text[-2000:]}")
                    time.sleep(.02)

            count = {"startup": 4, "haptics": 1}.get(args.mode, 0)
            # As on a device, where the daemon is asked during the launch: none at first, then a notification for each.
            opening = wait("first controllers=0", "launch controllers=0", seconds=65)
            for _ in range(count):
                opening = wait(f"connect controllers={count}")
            user, picture = find_picture(process.pid, deadline)
            user.PostMessageW.argtypes = [wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM]

            def send(slot=1, buttons=0, lx=0, ly=0, rx=0, ry=0, lt=0, rt=0):
                flags = slot << 32 | rt << 24 | lt << 16 | buttons
                axes = sum((a & 65535) << (16 * i) for i, a in enumerate((lx, ly, rx, ry)))
                if not user.PostMessageW(picture, 0x8321, flags, axes):
                    raise ctypes.WinError(ctypes.get_last_error())

            def control(slot, value):
                if not user.PostMessageW(picture, 0x8322, slot, value):
                    raise ctypes.WinError(ctypes.get_last_error())

            def measure(label):
                control(5, 1)
                time.sleep(args.seconds)
                control(5, 0)
                end = time.monotonic() + 4
                while time.monotonic() < end:
                    log = args.log.read_text("utf8", errors="replace")
                    hit = re.search(r"\[gamepad\] ms=(\d+) polls=(\d+) cpu=([\d.]+)% sample_us=([\d.]+)",
                                    log[measure.offset:])
                    if hit:
                        measure.offset += hit.end()
                        ms, polls, cpu, micro = map(float, hit.groups())
                        print(f"{label}: {polls*1000/ms:.2f} Hz, window CPU {cpu:.4f}% "
                              f"of one core, sampling wall {micro/(10*ms):.4f}%")
                        assert (polls > 0) == (label != "idle")
                        return
                    time.sleep(.05)
                raise RuntimeError("missing timing report")

            measure.offset = 0
            if args.mode == "disabled":
                send(buttons=0x1000)
                time.sleep(.4)
                assert process.poll() is None and "gamepad notification" not in args.log.read_text("utf8", errors="replace")
                return
            if args.mode == "startup":
                first = opening
                for i, value in enumerate(("0.000", "0.333", "0.667", "1.000")):
                    assert f"index={i} category=Xbox One battery={value} status=0" in first, first[-1400:]
                assert [int(n) for n in re.findall(r"gamepad unset, now (\d)", first)] == [0, 1, 2, 3], first[-1400:]
                notes = re.findall(r"gamepad notification connect index=(\d) listed=1 main=1",
                                   args.log.read_text("utf8", errors="replace"))
                assert sorted(notes) == list("0123"), notes
                measure("four")
                for i, value in enumerate(("0.000", "0.333", "0.667", "1.000")):
                    send(i+1, buttons=0x1000)
                    wait(f"pad={i} down=1 battery={value}")
                control(0, 0)
                wait(*(f"pad={i} down=0 battery={v}" for i,v in enumerate(("0.000","0.333","0.667","1.000"))))
                # Release in the background, then leave just slot 3 pressed.
                for i in range(1, 5):
                    send(i)
                send(4, buttons=0x1000)
                send(4)
                send(3, buttons=0x1000)
                time.sleep(.25)
                assert "pressed=1" not in args.log.read_text("utf8", errors="replace")[seen:]
                control(0, 1)
                wait("pad=2 down=1 battery=0.667")
                control(3, 1)
                time.sleep(.2)
                send(3)
                wait("pad=2 down=0 battery=0.333")
                for i in (4, 3, 2):
                    control(i, -2)
                    wait(f"notification disconnect index={i-1} listed=0 main=1", f"disconnect controllers={i-1}")
                measure("one")
                send(1, buttons=0x1000)
                wait("pad=0 down=1 battery=0.000")
                control(1, -2)
                wait("disconnect controllers=0")
                measure("idle")
                events = re.findall(r"gamepad pad=(\d) down=1", args.log.read_text("utf8", errors="replace"))
                assert events == list("012320"), events
                return

            if args.mode == "haptics":
                left, b, x, y, shoulder = 4, 0x2000, 0x4000, 0x8000, 0x100
                assert "localities=All,Default,Handles,Left Handle,Right Handle" in opening, opening[-1400:]

                def motors(low, high, seconds=6):
                    """The time at which the host drives the motors of slot 2 so; values within 2% of full."""
                    end = time.monotonic() + seconds
                    while time.monotonic() < end:
                        log = args.log.read_text("utf8", errors="replace")
                        for hit in re.finditer(r"\[gamepad\] motors slot=(\d) low=(\d+) high=(\d+) at=(\d+)\n", log[motors.offset:]):
                            slot, *speeds = map(int, hit.groups()[:3])
                            assert slot == 2
                            if all(want is None and v or want is not None and abs(v - want * 65535) < 1400
                                   for v, want in zip(speeds, (low, high))):
                                motors.offset += hit.end()
                                return int(hit[4])
                        assert process.poll() is None or low == 0, log[-2000:]
                        time.sleep(.01)
                    raise RuntimeError(f"motors never at {low} {high}\n{log[-3000:]}")

                motors.offset = 0
                send(2, left | x)
                begin = motors(None, 0)
                wait("engine=1 started=1 playing=1 error=none")
                length = motors(0, 0) - begin
                print(f"continuous event of 1000 ms: {length} ms")
                assert 900 <= length <= 1150
                send(2, left | b)
                begin = motors(None, None)
                print(f"transient: {motors(0, 0) - begin} ms")
                send(2, left | y)
                motors(1, 1)
                control(0, 0)  # behind other windows: still, and running again afterwards
                motors(0, 0, .5)
                time.sleep(.3)
                control(0, 1)
                motors(1, 1, .5)
                control(2, -2)  # unplugged in the middle of the pattern
                motors(0, 0, .5)
                wait("engine stopped reason=6", "disconnect controllers=0")
                # Y is still down in front again, so the App has started once more before the unplugging.
                text = args.log.read_text("utf8", errors="replace")
                assert re.findall(r"motors slot=2 low=(\d+) high=(\d+)", text)[-1] == ("0", "0")
                motors.offset = len(text)
                send(2, left)
                wait("connect controllers=1")
                time.sleep(.3)
                assert "motors" not in args.log.read_text("utf8", errors="replace")[motors.offset:]
                send(2, left | y)
                motors(1, 1)
                send(2, left | y | shoulder)
                motors(0, 0)
                assert process.wait(timeout=20) == 0
                return

            send()
            wait("connect controllers=1", "vendor=XInput Gamepad extended=1 snapshot=0")
            send(buttons=0x1000, lx=16384, ly=-32768)
            wait("A 1.000 pressed=1", "left 0.500 -1.000")
            send(buttons=0xe3f9, lx=-32768, ly=32767, rx=-16384, ry=32767, lt=128, rt=255)
            wait("A 0.000 pressed=0", "left -1.000 1.000",
                 "state A=0 BXY=111 dpad=1,1 right=-0.500,1.000 triggers=0.502,1.000 shoulders=11 sticks=11 menu=11")
            send(lx=100, ly=-100)
            wait("left 0.000 0.000")
            send(0)
            wait("disconnect controllers=0")
            send(3, buttons=0x1000)
            # Already held on connection. The down may precede observer
            # installation. A subsequent release must change the value.
            wait("connect controllers=1", "vendor=XInput Gamepad extended=1 snapshot=0")
            send(3)
            wait("A 0.000 pressed=0")
            # Press and release in one burst without waiting for callbacks.
            send(3, buttons=0x1000)
            send(3)
            wait("A 1.000 pressed=1")
            wait("A 0.000 pressed=0")
            send(0)
            text = wait("disconnect controllers=0")
            assert re.findall(r"^gamepad (connect|disconnect) controllers=", text, re.M) == [
                "connect", "disconnect", "connect", "disconnect"]
        finally:
            if process.poll() is None:
                process.kill()
            process.wait(timeout=10)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for option in ("runner", "scene", "cache", "shim", "log", "host-cache"):
        parser.add_argument("--" + option, type=Path, required=True)
    for option in ("app", "static-trust-cache", "cryptex-trust-cache"):
        parser.add_argument("--" + option, type=Path)
    parser.add_argument("--mode", choices=("startup", "hotplug", "haptics", "disabled"), default="hotplug")
    parser.add_argument("--seconds", type=float, default=5)
    verify(parser.parse_args())
