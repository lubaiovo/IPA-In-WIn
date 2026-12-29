"""Synthetic coverage for press-bounded DXGI RGB and pacing evidence."""
import csv
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

TOOLS = Path(__file__).resolve().parents[1] / "scripts" / "dev"
sys.path.insert(0, str(TOOLS))
from analyze_frame_content import analyze

RED = bytes((255, 0, 0))
GREEN = bytes((0, 255, 0))
BLUE = bytes((0, 0, 255))


class InputPacingTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.folder = Path(temporary.name)

    def record(self, frames, presses=None):
        fields = "frame,dxgi_present_us,captured,source,width,height,rgb_sha256,hash_us,changed"
        with (self.folder / "timing.csv").open("w", encoding="ascii", newline="") as stream:
            writer = csv.writer(stream)
            writer.writerow(fields.split(","))
            for index, (stamp, rgb) in enumerate(frames, 1):
                path = self.folder / ("frame.bmp" if index == 1 else f"frame-{index}.bmp")
                header = bytearray(54)
                # As the runner writes it (native/src/frame_capture_bmp.h): the reader checks both sizes.
                struct.pack_into("<2sIHHIIiiHHII", header, 0, b"BM", 58, 0, 0, 54, 40, 1, -1, 1, 32, 0, 4)
                path.write_bytes(header + rgb[::-1] + b"\xff")
                writer.writerow([index, stamp, 1, "UIWindow", 1, 1, hashlib.sha256(rgb).hexdigest(), 0, -1])
        client = dict(presented_frames=len(frames), exit_code=0,
                      captured_frame_times=[{"source": "UIWindow"}] * len(frames))
        (self.folder / "run.json").write_text(json.dumps({"client": client}), encoding="ascii")
        if presses is not None:
            self.write_events([{"pressed_qpc_us": stamp} for stamp in presses])

    def write_events(self, events):
        (self.folder / "events.json").write_text(json.dumps({"events": events}), encoding="ascii")

    def test_later_input_cannot_supply_earlier_rgb_change(self):
        self.record([(1000, RED), (2400, RED), (2900, RED), (3500, RED), (4800, GREEN), (5300, GREEN)],
                    [2000, 4000])
        first, second = analyze(self.folder)["presses"]
        self.assertIsNone(first["next_rgb_change_ms"])
        self.assertEqual(first["status"], "no_rgb_change_in_window")
        self.assertEqual((first["presented"], first["rgb_transitions"], first["consecutive_repeats"]), (3, 0, 3))
        self.assertEqual(first["last_presented_qpc_us"], 3500)
        self.assertEqual(first["content_change_intervals"]["count"], 0)
        self.assertEqual((second["status"], second["next_rgb_change_ms"], second["next_rgb_change_frame"]),
                         ("observed_rgb_change", .8, 5))

    def test_distinct_counts_and_interval_samples(self):
        self.record([(1000, RED), (2000, RED), (2500, GREEN), (3000, GREEN), (5500, RED), (5800, RED),
                     (7000, RED), (7900, BLUE)], [1500, 6000])
        report = analyze(self.folder)
        self.assertEqual((report["presented"], report["content_frames"], report["distinct"]), (8, 4, 3))
        first, second = report["presses"]
        self.assertEqual((first["reference_frame"], first["next_rgb_change_frame"]), (1, 3))
        self.assertEqual((first["presented"], first["rgb_transitions"], first["consecutive_repeats"]), (5, 2, 3))
        self.assertEqual(first["first_present_after_press_ms"], .5)
        self.assertEqual(first["presentation_intervals"]["count"], 4)
        self.assertAlmostEqual(first["presentation_intervals"]["p50_ms"], .5)
        self.assertEqual(first["content_change_intervals"]["count"], 1)
        self.assertEqual(first["content_change_intervals"]["p95_ms"], 3)
        self.assertEqual((second["reference_frame"], second["next_rgb_change_ms"]), (6, 1.9))

    def test_equal_microseconds_are_not_ordered_relative_to_press(self):
        self.record([(1000, RED), (2000, GREEN), (2000, BLUE), (3500, BLUE), (4000, RED), (4000, GREEN),
                     (4100, GREEN), (5000, BLUE)], [2000, 4000])
        first, second = analyze(self.folder)["presses"]
        self.assertEqual((first["reference_frame"], first["presented"], first["next_rgb_change_ms"]), (1, 1, None))
        self.assertEqual((second["reference_frame"], second["presented"], second["next_rgb_change_frame"]),
                         (4, 2, 8))
        self.assertEqual(second["next_rgb_change_ms"], 1)

    def test_without_pre_press_reference_or_post_press_present(self):
        self.record([(1000, RED), (8000, GREEN)], [500, 1200, 1400, 9000])
        early, empty, observed, late = analyze(self.folder)["presses"]
        self.assertEqual((early["status"], early["presented"], early["rgb_transitions"], early["consecutive_repeats"]),
                         ("no_reference_frame", 1, 0, 0))
        self.assertIsNone(early["next_rgb_change_ms"])
        self.assertEqual(empty["status"], "no_post_press_present")
        self.assertEqual(observed["next_rgb_change_ms"], 6.6)
        self.assertEqual(late["status"], "no_post_press_present")
        self.assertIsNone(late["last_presented_qpc_us"])

    def test_reject_bad_event_shape_and_clock(self):
        self.record([(1000, RED), (3000, BLUE)])
        cases = [{}, [None], [{}]]
        cases.extend([{"pressed_qpc_us": stamp}] for stamp in (0, -10, True, 2000.5, "2000"))
        cases.extend([{"pressed_qpc_us": stamp} for stamp in pair] for pair in ((2000, 2000), (2500, 2000)))
        for events in cases:
            with self.subTest(events=events):
                self.write_events(events)
                with self.assertRaisesRegex(ValueError, "input timeline"):
                    analyze(self.folder)

    def test_cli_preserves_report_without_events(self):
        self.record([(1000, RED), (3000, RED)])
        output = self.folder / "pacing.json"
        process = subprocess.run(
            [sys.executable, "-B", str(TOOLS / "analyze_frame_content.py"), str(self.folder), "--output", str(output)],
            capture_output=True, text=True, timeout=15, check=True)
        result = json.loads(process.stdout)
        self.assertEqual(result, json.loads(output.read_bytes()))
        self.assertNotIn("presses", result)
        self.assertEqual((result["presented"], result["consecutive_repeats"]), (2, 1))
        self.write_events([])
        self.assertEqual(analyze(self.folder)["presses"], [])


if __name__ == "__main__":
    unittest.main()
