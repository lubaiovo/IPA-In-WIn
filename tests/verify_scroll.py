"""Conservative scroll evidence for known synthetic vertical motion and controls."""
import json
from pathlib import Path
import struct
import sys
import tempfile
import unittest

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts/dev"))
from analyze_scroll import analyze, displacement, stripes


def write_bmp(path, image):
    h, w = image.shape
    header = struct.pack("<2sIII", b"BM", 54 + h*w*4, 0, 54)
    info = struct.pack("<IiiHH6I", 40, w, -h, 1, 32, 0, h*w*4, 0, 0, 0, 0)
    path.write_bytes(header + info + np.repeat(image[:, :, None], 4, axis=2).tobytes())


class Scroll(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.folder = Path(tmp.name)
        rng = np.random.default_rng(951)
        self.before, self.new = rng.integers(0, 256, size=(2, 768, 384), dtype=np.uint8)
        write_bmp(self.folder / "frame.bmp", self.before)
        self.reference, _ = stripes(self.folder / "frame.bmp")

    def compare(self, image, direction=-1):
        write_bmp(self.folder / "frame-2.bmp", image)
        current, _ = stripes(self.folder / "frame-2.bmp")
        return displacement(self.reference, current, direction)

    def test_both_directions_and_occlusion(self):
        for dy in (-123, -13, 65, 266):
            direction = int(np.sign(dy))
            moved = np.roll(self.before, dy, axis=0)
            moved[:105] = self.before[:105]
            moved[560:] = self.new[560:]
            self.assertEqual(self.compare(moved, direction)["dy_px"], dy)
            self.assertIsNone(self.compare(moved, -direction))

    def test_no_motion_refresh_and_small_patches(self):
        self.assertIsNone(self.compare(self.before))
        self.assertIsNone(self.compare(self.new))
        self.assertIsNone(self.compare(np.roll(self.before, -51, axis=1)))
        badge = self.before.copy()
        badge[140:210, :200] = self.before[280:350, :200]
        self.assertIsNone(self.compare(badge))
        flat = np.zeros_like(self.reference)
        self.assertIsNone(displacement(flat, flat, -1))

    def test_replaced_before_scrolling(self):
        events = {"events": [{"before":"frame.bmp", "x":40, "y":250, "end":[40, 50], "pressed_qpc_us":22100}]}
        (self.folder / "events.json").write_text(json.dumps(events))
        (self.folder / "timing.csv").write_text(
            "frame,dxgi_present_us,captured\n1,1000,1\n2,18000,0\n3,34000,1\n4,52100,1\n")
        write_bmp(self.folder / "frame-3.bmp", self.new)
        write_bmp(self.folder / "frame-4.bmp", np.roll(self.new, -125, axis=0))
        data, = analyze(self.folder)["captured_vertical_drags"]
        self.assertEqual(data["skipped_before_press"], 1)
        match = data["first_motion"]
        self.assertFalse(match["from_press_reference"])
        self.assertEqual((match["frame"], match["elapsed_ms"], match["dy_px"]), ("frame-4.bmp", 30, -125))


if __name__ == "__main__":
    unittest.main()
