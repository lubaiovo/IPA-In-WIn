"""Test keyboard evidence retention with simulated Win32 calls and a fake runner."""
import ctypes
from ctypes import wintypes
import hashlib
import inspect
import io
import json
from pathlib import Path
import plistlib
import tempfile
import unittest
from contextlib import redirect_stdout
from unittest.mock import patch

import verify_text_input_stress as stress


class Function:
    def __init__(self, function):
        self.function = function

    def __call__(self, *args):
        return self.function(*args)


class FakeRunner:
    def __init__(self, command, output, scenario):
        self.pid = 123
        self.returncode = None
        self.scenario = scenario
        self.output = output
        self.messages = []
        self.killed = False
        self.dead = False
        self.report = Path(command[command.index("--report") + 1])
        self.report.write_text(json.dumps({"client": {
            "exit_code": 1 if scenario == "result_failure" else 0,
            "fault": "synthetic fault" if scenario == "result_failure" else None,
        }}), encoding="utf8")
        self.emit("input cycle 1 opening\nUIKeyboardDidShowNotification 0,583 390x261\n"
                  "text field ready, key window 1, editing 1\n")
        self.GetClassNameW = Function(self.window_class)
        self.GetClientRect = Function(self.client_rect)
        self.PostMessageW = Function(self.post_message)

    def emit(self, text):
        self.output.write(text.encode())
        self.output.flush()

    def window_class(self, hwnd, buffer, size):
        buffer.value = "IPAWorkbench.NativePicture"
        return len(buffer.value)

    def client_rect(self, hwnd, pointer):
        if self.scenario == "rect_failure":
            return 0
        rect = ctypes.cast(pointer, ctypes.POINTER(wintypes.RECT)).contents
        rect.left, rect.top, rect.right, rect.bottom = 0, 0, 780, 1688
        return 1

    def post_message(self, hwnd, message, buttons, position):
        self.messages.append((message, buttons, position))
        if self.scenario == "send_failure":
            return 0
        if message == 0x202:
            index = len(self.messages) // 2 - 1
            marker = ('change 0+0 "h"', 'change 1+0 "i"', 'change 2+0 "h"',
                      'change 2+1 ""', 'text "hi"')[index]
            if self.scenario == "wrong_character" and index == 1:
                marker = 'change 1+0 "h"'
                self.dead = True
            self.emit(marker + "\n")
            if index == 4:
                self.emit("UIKeyboardDidHideNotification 0,844 390x261\ninput cycle 1 complete\n")
        return 1

    def poll(self):
        if self.dead:
            self.returncode = 9
        return self.returncode

    def kill(self):
        self.killed = True
        self.returncode = -9

    def wait(self, timeout):
        if self.returncode is None:
            self.returncode = 0
        return self.returncode


class KeyboardEvidenceTests(unittest.TestCase):
    def exercise(self, scenario):
        with tempfile.TemporaryDirectory(prefix="keyboard-evidence-unit-") as directory:
            root = Path(directory)
            paths = []
            for name in ("runner.exe", "SceneHost.app", "NativeTextInputStress.app", "cache", "shim.dylib"):
                path = root / name
                if path.suffix == ".app":
                    path.mkdir()
                    (path / "TestExecutable").write_bytes(name.encode())
                    (path / "Info.plist").write_bytes(plistlib.dumps({"CFBundleExecutable": "TestExecutable"}))
                else:
                    path.write_bytes(name.encode())
                paths.append(path)
            log = root / "keyboard.log"
            created = []
            sleeps = []

            def launch(command, *, stdout, stderr, creationflags):
                self.assertEqual(command[command.index("--exec-timeout-ms") + 1], "180000")
                process = FakeRunner(command, stdout, scenario)
                created.append(process)
                return process

            with patch.object(stress.subprocess, "Popen", side_effect=launch), \
                    patch.object(stress, "find_picture", side_effect=lambda pid, deadline: (created[0], 456)), \
                    patch.object(stress.time, "sleep", side_effect=sleeps.append), \
                    patch.object(stress.ctypes, "get_last_error", return_value=5), \
                    redirect_stdout(io.StringIO()):
                if scenario == "wrong_character":
                    with self.assertRaisesRegex(RuntimeError, 'before change 1\\+0 "i"'):
                        stress.verify(*paths, log, rounds=1)
                elif scenario in ("rect_failure", "send_failure"):
                    with self.assertRaises(OSError):
                        stress.verify(*paths, log, rounds=1)
                else:
                    result = stress.verify(*paths, log, rounds=1)
                    self.assertEqual(result, (scenario == "success",
                                              "synthetic fault" if scenario == "result_failure" else None))

            retained = list(root.glob("keyboard-failure-*"))
            if scenario == "success":
                self.assertEqual(retained, [])
                self.assertEqual(sleeps, [0.1] * 10)
                expected = []
                for key in ("h", "i", "h", "delete", "return"):
                    x, y = stress.KEYS[key]
                    position = (2 * y) << 16 | (2 * x)
                    expected.extend(((0x201, 1, position), (0x202, 0, position)))
                self.assertEqual(created[0].messages, expected)
                return

            self.assertEqual(len(retained), 1)
            self.assertTrue((retained[0] / "run.json").is_file())
            records = [json.loads(line) for line in
                       (retained[0] / "input-evidence.jsonl").read_text(encoding="utf8").splitlines()]
            self.assertTrue(records)
            times = [entry["observed_ns"] for entry in records]
            self.assertEqual(times, sorted(times))
            metadata = records[0]
            self.assertEqual(metadata["event"], "command")
            encoded = json.dumps(metadata["command"], ensure_ascii=False, separators=(",", ":")).encode("utf8")
            self.assertEqual(metadata["command_sha256"], hashlib.sha256(encoded).hexdigest())
            self.assertEqual(metadata["rounds"], 1)
            self.assertEqual([item["role"] for item in metadata["artifacts"]], ["runner", "scene", "app", "shim"])
            for artifact in metadata["artifacts"]:
                self.assertEqual(artifact["sha256"], hashlib.sha256(Path(artifact["path"]).read_bytes()).hexdigest())
            window = next(entry for entry in records if entry["event"] == "window")
            self.assertEqual(window["hwnd"], 456)
            self.assertEqual(window["window_class"], "IPAWorkbench.NativePicture")
            for entry in records:
                if entry["event"] in ("message", "client_rect"):
                    self.assertLessEqual(entry["before_ns"], entry["after_ns"])
                    self.assertEqual(entry["hwnd"], 456)
                    self.assertEqual(bool(entry["result"]), entry["success"])
                if entry["event"] == "marker_observed":
                    self.assertGreaterEqual(entry["found"], entry["begin"])
                    self.assertEqual(entry["end"], entry["found"] + len(entry["marker"].encode()))

            if scenario == "wrong_character":
                self.assertEqual(sleeps, [0.1] * 4)
                messages = [entry for entry in records if entry["event"] == "message"]
                self.assertEqual([(entry["key"], entry["phase"]) for entry in messages],
                                 [("h", "down"), ("h", "up"), ("i", "down"), ("i", "up")])
                self.assertEqual(messages[2]["logical_point"], [290, 655])
                self.assertEqual(messages[2]["pixel_point"], [580, 1310])
                self.assertEqual(messages[2]["client_rect"], [0, 0, 780, 1688])
                self.assertTrue(all(entry["success"] and entry["error"] == 0 for entry in messages))
                self.assertEqual(records[-2]["event"], "marker_exit")
                self.assertEqual(records[-2]["marker"], 'change 1+0 "i"')
                self.assertEqual(records[-1]["event"], "failure")
            elif scenario == "result_failure":
                self.assertEqual(sleeps, [0.1] * 10)
                self.assertEqual(records[-1]["event"], "result")
                self.assertFalse(records[-1]["passed"])
            else:
                self.assertEqual(sleeps, [])
                failed = records[-2]
                self.assertEqual(failed["event"], "client_rect" if scenario == "rect_failure" else "message")
                self.assertFalse(failed["success"])
                self.assertEqual(failed["error"], 5)
                self.assertTrue(created[0].killed)

    def test_success_keeps_original_messages_and_cadence(self):
        self.assertEqual(inspect.signature(stress.verify).parameters["rounds"].default, 12)
        self.exercise("success")

    def test_wrong_character_preserves_incremental_evidence(self):
        self.exercise("wrong_character")

    def test_failed_result_preserves_evidence(self):
        self.exercise("result_failure")

    def test_rectangle_failure_is_explicit_and_preserved(self):
        self.exercise("rect_failure")

    def test_send_failure_is_preserved(self):
        self.exercise("send_failure")


if __name__ == "__main__":
    unittest.main()
