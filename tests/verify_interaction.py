"""Validate gesture timing, distinct target states and missing evidence."""
import csv
import hashlib
import json
from pathlib import Path
import struct
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts/dev"))
from analyze_interaction import verify


class InteractionTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.folder = Path(tmp.name)
        self.case = dict(bundle="app", sha256="sample", steps=[
            dict(state="a", pixels=[[0, 0, 255, 0, 0]], tap=[1, 0]),
            dict(state="b", pixels=[[0, 0, 0, 255, 0]], tap=[0, 0]),
            dict(state="a", pixels=[[0, 0, 255, 0, 0]])])
        self.log = dict(bundle="app", ipa="sample", runner="r", shim="s", scene="h",
                        renderer="test", network=False, seconds=2, exit=124, size_pt=[2, 1],
                        captured=4, drags=[None, None],
                        expected_taps=[[[1, 0, 0, 0, 0]], [[0, 0, 0, 255, 0]]], events=[
                            dict(x=1, y=0, end=[1, 0], before="frame.bmp", pressed_qpc_us=1100,
                                 pressed=.001, elapsed=.0011),
                            dict(x=0, y=0, end=[0, 0], before="frame-3.bmp", pressed_qpc_us=2100,
                                 pressed=.002, elapsed=.0021)])
        self.run = dict(network_enabled=False, server=dict(fault=None), service_shutdown={}, client=dict(
            first_present_after_start_us=500, exit_code=124, presented_frames=4,
            captured_frame_times=[dict(source="UIWindow")]*4))
        red, green, blue = bytes([255, 0, 0]), bytes([0, 255, 0]), bytes([0, 0, 255])
        with (self.folder / "timing.csv").open("w", newline="") as f:
            rows = csv.writer(f)
            rows.writerow("frame,dxgi_present_us,captured,source,width,height,rgb_sha256,hash_us,changed".split(","))
            for i, (stamp, rgb) in enumerate([(1000, red), (1200, blue), (2000, green), (2500, red)], 1):
                bmp = self.folder / ("frame.bmp" if i == 1 else f"frame-{i}.bmp")
                header = bytearray(54)
                # As the runner writes it (native/src/frame_capture_bmp.h): the reader checks both sizes.
                struct.pack_into("<2sIHHIIiiHHII", header, 0, b"BM", 62, 0, 0, 54, 40, 2, -1, 1, 32, 0, 8)
                bmp.write_bytes(header + rgb[::-1] + bytes(5))
                rows.writerow([i, stamp, 1, "UIWindow", 2, 1, hashlib.sha256(rgb+bytes(3)).hexdigest(), 0, -1])

    def report(self, rounds=1):
        (self.folder / "events.json").write_text(json.dumps(self.log))
        (self.folder / "run.json").write_text(json.dumps(self.run))
        return verify(self.folder, self.case, rounds)

    def test_highlight_is_not_target(self):
        result = self.report()
        self.assertEqual([r["elapsed_ms"] for r in result["transitions"]], [.9, .4])
        self.assertEqual(result["content"]["presses"][0]["next_rgb_change_ms"], .1)

    def test_missing_round_and_wrong_package(self):
        with self.assertRaises(ValueError):
            self.report(2)
        self.log["ipa"] = "different"
        with self.assertRaises(ValueError):
            self.report()

    def test_missing_or_late_state(self):
        self.log["events"][1]["pressed_qpc_us"] = 1900
        self.log["events"][1]["pressed"] = .0018
        with self.assertRaisesRegex(ValueError, "missing target"):
            self.report()

    def test_clock_or_release_mismatch(self):
        self.log["events"][1]["pressed"] = .0018
        with self.assertRaisesRegex(ValueError, "timeline"):
            self.report()
        self.log["events"][1]["pressed"] = .002
        self.log["events"][0]["elapsed"] = .002
        with self.assertRaisesRegex(ValueError, "timeline"):
            self.report()

    def test_wrong_capture_drag_or_server_fault(self):
        for key, value in [("drags", [None, [0, 0, 500]]), ("captured", 5)]:
            old, self.log[key] = self.log[key], value
            with self.assertRaises(ValueError):
                self.report()
            self.log[key] = old
        self.run["server"]["fault"] = "crash"
        with self.assertRaises(ValueError):
            self.report()

    def test_resources(self):
        self.log["resource_interval_seconds"] = .25
        rows = [dict(elapsed_s=t, cpu_100ns=i, working_set=100, peak_working_set=120,
                     private_bytes=60) for i,t in enumerate((0, .003, .004))]
        path = self.folder / "resources.json"

        def measure(cpu=2e-7):
            path.write_text(json.dumps(dict(host_timeout=False, final_cpu_s=cpu, samples=rows)))
            return self.report()["resources"]

        self.assertIsNone(measure()["before_end"])
        self.assertEqual(measure()["max_gap_s"], .003)
        with self.assertRaisesRegex(ValueError, "CPU total"):
            measure(0)
        rows[1]["cpu_100ns"] = 3
        with self.assertRaisesRegex(ValueError, "non-monotonic"):
            measure()
        rows[1]["cpu_100ns"] = 1
        rows[0]["elapsed_s"] = .0012
        with self.assertRaisesRegex(ValueError, "cover input"):
            measure()

    def test_fault_and_wrong_press(self):
        self.run["client"]["fault"] = "guest fault"
        with self.assertRaises(ValueError):
            self.report()
        del self.run["client"]["fault"]
        self.log["events"][1]["x"] = 1
        with self.assertRaises(ValueError):
            self.report()


if __name__ == "__main__":
    unittest.main()
