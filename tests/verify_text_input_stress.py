"""Exercise repeated real keyboard input over a Metal view and system material."""
import argparse
import ctypes
from ctypes import wintypes
from contextlib import ExitStack
import hashlib
import json
import plistlib
import shutil
from pathlib import Path
import subprocess
import sys
import tempfile
import time
import uuid

from verify_text_input import find_picture, KEYS, WIDTH, HEIGHT


def input_artifact(role, path):
    """Identify only the executables used by this self-contained input test."""
    path = Path(path)
    try:
        if path.is_dir():
            executable = path.stem
            info = path / "Info.plist"
            if info.is_file():
                with info.open("rb") as source:
                    executable = plistlib.load(source).get("CFBundleExecutable", executable)
            path = path / executable
        digest = hashlib.sha256()
        size = 0
        with path.open("rb") as source:
            for chunk in iter(lambda: source.read(1024 * 1024), b""):
                digest.update(chunk)
                size += len(chunk)
        return {"role": role, "path": str(path), "sha256": digest.hexdigest(), "size": size}
    except (OSError, ValueError, TypeError) as exc:
        return {"role": role, "path": str(path), "error": str(exc)}


def verify(runner, scene, app, cache, shim, log, rounds=12, *, trace_keys=False, test_device=None):
    log = Path(log)
    with tempfile.TemporaryDirectory(prefix="ipa-keyboard-") as directory, log.open("wb") as output, ExitStack() as resources:
        temporary = Path(directory)
        if test_device is not None:
            # Preserve the original independent tutorial test volume. No
            # change to the fresh-device path used by the main regression.
            shutil.copytree(test_device, temporary / "device")
        evidence = resources.enter_context((temporary / "input-evidence.jsonl").open("w", encoding="utf8"))

        def record(event, **fields):
            evidence.write(json.dumps({"event": event, "observed_ns": time.monotonic_ns(), **fields},
                                      ensure_ascii=False, separators=(",", ":")) + "\n")
            evidence.flush()

        report = temporary / "run.json"
        settings = temporary / "display.json"
        settings.write_text(json.dumps({"profile": "iphone13", "orientation": "portrait"}), encoding="utf8")
        command = [
            runner, scene, "--client-app", app, "--dyld-cache", cache, "--dyld-start",
            "--launchd-service", "com.apple.frontboard.systemappservices", "--shim", shim,
            "--hidden-window", "--mute-audio", "--fast-faults", "--report", report, "--device-state", temporary / "device",
            "--display-settings", settings, "--exec-timeout-ms", 180000,
            *(["--diag-env", "IPA_TEXT_INPUT_TRACE=1", "--diag-env", "IPA_TEXT_INPUT_KEYS=1",
               "--diag-env", "IPA_TRACE_RENDER_SLOTS=1"] if trace_keys else []),
            "--", "dev.ipaworkbench.native.nativetextinputstress",
        ]
        command = [str(item) for item in command]
        encoded_command = json.dumps(command, ensure_ascii=False, separators=(",", ":")).encode("utf8")
        record("command", command=command, command_sha256=hashlib.sha256(encoded_command).hexdigest(),
               rounds=rounds, clock="time.monotonic_ns", artifacts=[
                   input_artifact(role, path) for role, path in
                   (("runner", runner), ("scene", scene), ("app", app), ("shim", shim))])
        process = subprocess.Popen(command, stdout=output, stderr=subprocess.STDOUT,
                                   creationflags=subprocess.CREATE_NO_WINDOW)
        deadline = time.monotonic() + 200
        keep_failure = False
        cycle = 0
        record("process", pid=process.pid, deadline_monotonic=deadline)

        def retain_failure():
            destination = log.parent / (log.stem + "-failure-" + uuid.uuid4().hex)
            try:
                shutil.copytree(temporary, destination)
                print(f"Retained keyboard failure at {destination}", flush=True)
            except OSError as exc:
                # Preserve the original test error and its external log.
                print(f"Could not copy keyboard failure evidence: {exc}", file=sys.stderr, flush=True)

        def wait_for(text, begin=0):
            expected = text.encode()
            record("marker_wait", cycle=cycle, marker=text, begin=begin)
            while time.monotonic() < deadline:
                contents = log.read_bytes()
                found = contents.find(expected, begin)
                if found >= 0:
                    end = found + len(expected)
                    record("marker_observed", cycle=cycle, marker=text, begin=begin, found=found,
                           end=end, log_bytes=len(contents))
                    return end
                if process.poll() is not None:
                    record("marker_exit", cycle=cycle, marker=text, begin=begin,
                           log_bytes=len(contents), exit_code=process.returncode)
                    raise RuntimeError(f"runner exited {process.returncode} before {text}")
                time.sleep(0.05)
            record("marker_timeout", cycle=cycle, marker=text, begin=begin)
            raise RuntimeError(f"timeout waiting for {text}")

        try:
            user32, picture = find_picture(process.pid, deadline)
            user32.PostMessageW.argtypes = [wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM]
            name = ctypes.create_unicode_buffer(256)
            class_result = user32.GetClassNameW(wintypes.HWND(picture), name, len(name))
            record("window", hwnd=int(picture), window_class=name.value, class_result=int(class_result))
            cursor = 0
            for cycle in range(1, rounds + 1):
                cursor = wait_for(f"input cycle {cycle} opening", cursor)
                wait_for("UIKeyboardDidShowNotification", cursor)
                cursor = wait_for("text field ready, key window 1, editing 1", cursor)
                area = wintypes.RECT()
                before = time.monotonic_ns()
                rect_result = user32.GetClientRect(wintypes.HWND(picture), ctypes.byref(area))
                after = time.monotonic_ns()
                rect_error = ctypes.get_last_error() if not rect_result else 0
                client_rect = [area.left, area.top, area.right, area.bottom]
                record("client_rect", cycle=cycle, hwnd=int(picture), rect=client_rect,
                       before_ns=before, after_ns=after, result=int(rect_result),
                       success=bool(rect_result), error=rect_error)
                if not rect_result:
                    raise ctypes.WinError(rect_error)
                for key, marker in (
                    ("h", 'change 0+0 "h"'), ("i", 'change 1+0 "i"'), ("h", 'change 2+0 "h"'),
                    ("delete", 'change 2+1 ""'), ("return", 'text "hi"'),
                ):
                    x, y = KEYS[key]
                    pixel_x, pixel_y = round(x * area.right / WIDTH), round(y * area.bottom / HEIGHT)
                    position = pixel_y << 16 | pixel_x
                    for message, buttons in ((0x201, 1), (0x202, 0)):
                        before = time.monotonic_ns()
                        sent = user32.PostMessageW(wintypes.HWND(picture), message, buttons, position)
                        after = time.monotonic_ns()
                        send_error = ctypes.get_last_error() if not sent else 0
                        record("message", cycle=cycle, key=key, phase="down" if buttons else "up",
                               hwnd=int(picture), message=message, buttons=buttons, position=position,
                               logical_point=[x, y], pixel_point=[pixel_x, pixel_y], client_rect=client_rect,
                               before_ns=before, after_ns=after, result=int(sent),
                               success=bool(sent), error=send_error)
                        if not sent:
                            raise ctypes.WinError(send_error)
                        time.sleep(0.1)
                    cursor = wait_for(marker, cursor)
                cursor = wait_for("UIKeyboardDidHideNotification", cursor)
                cursor = wait_for(f"input cycle {cycle} complete", cursor)
                print(f"PASS keyboard cycle {cycle}/{rounds}", flush=True)
            process.wait(timeout=max(1, deadline - time.monotonic()))
        except Exception as exc:
            keep_failure = True
            record("failure", cycle=cycle, exception=type(exc).__name__, detail=str(exc))
            raise
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=10)
            if keep_failure:
                retain_failure()
        result = json.loads(report.read_text(encoding="utf8"))["client"]
        passed = result["exit_code"] == 0 and not result["fault"]
        record("result", exit_code=result["exit_code"], fault=bool(result["fault"]), passed=passed)
        if not passed:
            retain_failure()
        return passed, result["fault"]


if __name__ == "__main__":
    root = Path(__file__).resolve().parents[1]
    sys.path.insert(0, str(root / "scripts"))
    from build_native_dyld_sample import build_system_sample
    build = root / ".build"
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--runner", type=Path, default=build / "native/Release/ipa-runner-staged.exe")
    cli.add_argument("--shim", type=Path, default=build / "native-guest/IPAShim-staged.dylib")
    cli.add_argument("--log", type=Path, default=build / "reports/pubg-input31/keyboard-stress.log")
    cli.add_argument("--trace-keys", action="store_true", help="instrument only this owned test application's keyboard")
    cli.add_argument("--trace-hit-path", action="store_true", help="also record active, containing and nearest key hits")
    cli.add_argument("--scene-host", type=Path, default=build / "native-guest/SceneHost.app")
    cli.add_argument("--copy-test-device", type=Path, help="start from a copy of a prepared keyboard test volume")
    args = cli.parse_args()
    if args.trace_hit_path:
        args.trace_keys = True
    if args.log.exists():
        cli.error("choose an unused log path")
    args.log.parent.mkdir(parents=True, exist_ok=True)
    # Keep the diagnostic executable and its hash alongside this run's log.
    # The dyld suite links the same bundle name without trace instrumentation.
    probe_dir = args.log.resolve().with_suffix(".artifacts")
    probe_dir.mkdir()
    app = build_system_sample("NativeTextInputStress", "text_input.m", "-DINPUT_STRESS=12",
                              *(["-DINPUT_TRACE_DIAGNOSTIC"] if args.trace_keys else []),
                              *(["-DINPUT_TRACE_HIT_PATH"] if args.trace_hit_path else []),
                              *"-framework UIKit -framework Metal -framework QuartzCore -framework CoreGraphics -framework Foundation -lobjc -fobjc-arc".split(),
                              output_dir=probe_dir)
    passed, detail = verify(args.runner.resolve(), args.scene_host.resolve(),
                            app, build / "dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e",
                            args.shim.resolve(), args.log.resolve(), trace_keys=args.trace_keys,
                            test_device=args.copy_test_device)
    if args.trace_keys:
        trace = args.log.read_bytes()
        if b"[text-input-keys] enabled=1" not in trace or b"[text-input-keys] seq=" not in trace:
            raise RuntimeError("missing keyboard trace")
        if args.trace_hit_path and b"[text-input-keys] hit_path=1" not in trace:
            raise RuntimeError("missing hit path diagnostics")
    print(f"{'PASS' if passed else 'FAIL'} repeated keyboard with system material: {detail}")
    sys.exit(0 if passed else 1)
