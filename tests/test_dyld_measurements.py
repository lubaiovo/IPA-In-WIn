"""Fault injection for the full-suite scheduler and timing gates. No guest required."""
import contextlib
import io
import subprocess
import tempfile
import threading
import time
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import Mock, patch

import verify_busy_windows
import verify_native_dyld as dyld
from verify_overlay_input import panel_pixels


class Measurements(unittest.TestCase):
    def setUp(self):
        self.group = dyld.Group(lambda: None, (), False)
        self.group.start = time.monotonic()
        output = contextlib.redirect_stdout(io.StringIO())
        output.__enter__()
        self.addCleanup(output.__exit__, None, None, None)

    def test_phases(self):
        groups = dyld.QUIET_GROUPS | dyld.MIXED_GROUPS | {"basic_tests"}
        a = dyld.select_groups(groups, "quiet")
        b = dyld.select_groups(groups, "concurrent")
        self.assertEqual(a | b, groups)
        self.assertEqual(a & b, {"window_timing", "scene_services"})
        self.assertEqual(dyld.select_groups(groups, "audio8"), {"audio", "http_audio"})
        self.assertEqual(dyld.select_groups(groups, "audio,scrolling"), {"audio", "scrolling"})

    def test_one_observation_only(self):
        for valid, within in ((True, False), (False, True), (True, True)):
            probe = Mock(side_effect=[(valid, within, 200), (True, True, 190)])
            self.group.measure("stall", probe)
            probe.assert_called_once_with()
            row = self.group.checks[-1]
            self.assertEqual(row["passed"], valid and within)
            self.assertEqual(row["detail"], 200)

    def test_both_display_modes_once(self):
        for count, duration in ((29, 100), (30, 200), (3, 990), (30, 199)):
            data = {"pictures_that_moved": count, "longest_still_ms": duration}
            good = {"pictures_that_moved": 35, "longest_still_ms": 100}
            with patch.object(verify_busy_windows, "run", side_effect=[data, good]) as run:
                self.group.measure_window("busy", "busy", verify_busy_windows.verify, *([None] * 5))
            row = self.group.checks[-1]
            self.assertEqual(row["passed"], count == 30 and duration == 199)
            self.assertEqual(row["detail"], {"240hz": data, "unlocked": good})
            self.assertEqual([c.args[6] for c in run.call_args_list], [False, True])

    def test_bad_drag_and_missing_touch(self):
        from verify_even_scrolling import check_scroll, evenness
        smooth = evenness([(i / 60, 10 * i) for i in range(64)], 60)
        result = dict(wheel=smooth, drag=smooth, touches=dict(events=72, refreshes=72, moves=140))
        self.assertIs(check_scroll(result), result)
        with self.assertRaises(AssertionError):
            check_scroll(dict(result, touches=dict(result["touches"], moves=139)))
        # Alternate long and short steps with unchanged distance and cadence.
        uneven = evenness([(i / 60, 10 * i + 3 * (i % 2)) for i in range(64)], 60)
        for part in ("wheel", "drag"):
            with self.assertRaises(AssertionError):
                check_scroll(dict(result, **{part: uneven}))

    def test_burst_rejects_the_previous_picture(self):
        pair = "12 pictures in 300 ms, longest wait 135 ms: right\non the screen ff00ff00: right\n"
        for bad in (False, True):
            middle = "on the screen ff00ff00: WRONG" if bad else "on the screen ff0000ff: right"
            log = pair + pair.splitlines()[0] + "\n" + middle + "\n" + pair + ("FAIL" if bad else "PASS") + " gles burst"
            valid, within, _ = dyld.gles_burst_result(subprocess.CompletedProcess([], int(bad), log, ""))
            self.assertEqual(valid and within, not bad)

    def test_every_video_presentation_required(self):
        from verify_web_video import check_video_extent
        frames = [dict(name=name, pixels=[(255, 0, 0, 255)] * 9) for name in ("frame.bmp", "frame-2.bmp")]
        times = "frame,captured\n1,1\n2,1\n"
        self.assertTrue(check_video_extent(frames, times, 2)[0])
        self.assertFalse(check_video_extent(frames[:1], times, 2)[0])
        frames[1]["pixels"][0] = (0, 0, 0, 255)
        self.assertFalse(check_video_extent(frames, times, 2)[0])

    def test_close_timeout_after_paste(self):
        import verify_paste_buttons as paste
        with tempfile.TemporaryDirectory() as tmp, patch.object(paste, "Window") as window, \
                patch.object(paste, "until") as until, patch.object(paste.subprocess, "Popen") as spawn:
            until.side_effect = [(True, 1), (((1, 1, 2, 2), (1, 2, 2)), 1)]
            window.return_value.wait.return_value = (None, "V")
            spawn.return_value.wait.side_effect = [subprocess.TimeoutExpired("guest", 20), 0]
            with self.assertRaises(subprocess.TimeoutExpired):
                paste.one(*(["fixture"] * 5), Path(tmp) / "log", Path(tmp) / "app", paste.CASES[1], 90)
            self.assertEqual(spawn.return_value.wait.call_args_list[0].args, (20,))
            spawn.return_value.kill.assert_called_once()

    def test_wheel_overshoot(self):
        import verify_window_keyboard as keys
        window = Mock(seen=0)
        window.text.return_value = ""
        for rest in (330, 434):
            window.wait.side_effect = [(None, n) for n in (100, rest, 1300, 0, 240, 0, 100, 1)]
            with patch.object(keys.time, "sleep"):
                if rest == 330:
                    keys.scroll(window, {})
                else:
                    with self.assertRaises(AssertionError):
                        keys.scroll(window, {})

    def test_layer_delivery(self):
        from verify_sample_layers import check_delivery
        colours = [(name, 2) for name in "RGBR"]
        counts = [32, 80, 113, 20, 326, 578]
        check_delivery(counts, colours)
        counts[3] -= 1
        with self.assertRaises(AssertionError):
            check_delivery(counts, colours)
        counts[3] += 1
        colours[2] = ("B", 2.7)
        with self.assertRaises(AssertionError):
            check_delivery(counts, colours)

    def test_missed_metal_and_web_frames(self):
        import build_scene_host
        args = SimpleNamespace(cache=Path("cache"), shim=Path("shim"), include_pending=False, only=None)
        with patch.object(build_scene_host, "build"), patch.object(dyld, "build_system_sample"), \
                patch.dict(dyld.os.environ, IPA_D3D12_WARP="1"):
            suite = dyld.Suite()
            dyld.add_system_groups(suite, args, Path("tree"))
            groups = {g.name: g for g in suite.groups}

            def execute(name, *params, **kwargs):
                if name == "metal-presentwaits":
                    # The sample returns 8 when the hundred intervals include one extra refresh.
                    out = "16.833 ms between pictures" if bad else "timed presents hold up nothing"
                    return subprocess.CompletedProcess([], 8 if bad else 0, out, "")
                if name == "web-gl":
                    out = f"empty 60 frames {5600 if bad else 5599} ms\nwebgl 60 frames 2500 ms\nweb gl passed"
                    return subprocess.CompletedProcess([], 0, out, "")
                return subprocess.CompletedProcess([], 0, "absolute deadline and drawable callbacks verified\n"
                                                    "rate 1.0 page: playing 20 ticks in 1 s 20 ticks in 1 s", "")

            for bad in (False, True):
                self.group.checks.clear()
                for name in ("metal_timing", "web_rate"):
                    groups[name].function(self.group, execute)
                failed = {r["name"] for r in self.group.checks if not r["passed"]}
                self.assertEqual(failed, {"guest-metal-presentwaits", "web-animation-frames-keep-the-screen-rate"}
                                 if bad else set())

    def test_wait_for_the_control(self):
        import struct
        with tempfile.TemporaryDirectory() as folder:
            file = Path(folder) / "frame.bmp"
            bmp = bytearray(54 + 4 * 390 * 844)
            struct.pack_into("<I", bmp, 10, 54)
            struct.pack_into("<ii", bmp, 18, 390, -844)
            file.write_bytes(bmp)
            self.assertFalse(panel_pixels(file, 390, 844, before_press=True))
            offset = 54 + 4 * (80 * 390 + 46)
            bmp[offset:offset + 32] = bytes([128, 0, 128, 255]) * 8
            file.write_bytes(bmp)
            self.assertTrue(panel_pixels(file, 390, 844, before_press=True))

    def test_sample_before_the_layer_change(self):
        from PySide6.QtGui import QImage, QColor
        import verify_sample_layers as layers

        with tempfile.TemporaryDirectory() as directory:
            log = Path(directory) / "guest.log"
            seen = {}
            updates = []

            def start(cmd, **kwargs):
                folder = Path(cmd[cmd.index("--capture-frame") + 1]).parent

                class Writer:
                    step = 0
                    returncode = 0

                    def poll(self):
                        return 0 if self.step == 6 else None

                    def advance(self, *args):
                        if self.step == 6:
                            return 0
                        self.step += 1
                        image = QImage(2, 2, QImage.Format.Format_RGB32)
                        # The poll which sees each marker already sees the
                        # *next* state. Picking the newest file is too late.
                        image.fill(QColor("black" if self.step % 2 == 0 else "red"))
                        image.save(str(folder / f"frame-{self.step}.bmp"))
                        if self.step % 2 == 0:
                            second = (4, 8, 11)[self.step // 2 - 1]
                            with log.open("ab") as stream:
                                stream.write(f"LAYER {second} s 2 frames=30\n".encode())

                    def wait(self, *args):
                        return 0
                writer = Writer()
                writer.advance()
                updates.append(writer.advance)
                return writer

            with patch.object(layers.subprocess, "Popen", start), patch.object(layers.time, "sleep", lambda _: updates[0]()):
                layers.run("runner", "scene", "app", "cache", "shim", log, 10, "movie", seen)
            self.assertEqual(set(seen), {4, 8, 11})
            self.assertTrue(all(image.pixelColor(0, 0).red() == 255 for image in seen.values()))

    def test_only_one_timing_worker(self):
        suite = dyld.Suite()
        ready = threading.Barrier(2, timeout=5)
        done = threading.Event()
        order = []

        @suite.timed
        def first(check, execute):
            ready.wait()
            order.append("first")
            done.set()
            check("first", True, None)

        @suite.parallel
        def other(check, execute):
            ready.wait()
            check("other", True, None)

        @suite.timed
        def second(check, execute):
            order.append("second")
            check("second", done.is_set(), None)

        @suite.exclusive
        def counter(check, execute):
            order.append("counter")
            check("counter", True, None)

        with tempfile.TemporaryDirectory() as directory, patch.object(dyld, "REPORTS", Path(directory)):
            checks = suite.run(2, lambda: None)
        self.assertEqual(order, ["counter", "first", "second"])
        self.assertEqual([c["name"] for c in checks], ["first", "other", "second", "counter"])
        self.assertTrue(all(c["passed"] for c in checks))


if __name__ == "__main__":
    unittest.main()
