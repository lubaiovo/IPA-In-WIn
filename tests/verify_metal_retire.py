"""Check task separation and incomplete records in Metal timing reports."""
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts" / "dev"))
from metal_retire import analyze

ENCODE = "[metal-encode] pid=7 ticket=8 draws=5 pages=1 reused=1 upload_bytes=8 encode_us=10 surface_us=2 submit_us=1"
RETIRE = "[metal-retire] pid=7 ticket=8 surfaces=1 downloads=0 gpu_us=41 wait_us=40 surface_us=3 tail_us=7"
CALLBACK = "[metal-callback] pid=7 ticket=8 handlers=1 schedule_us=15 retire_us=56 dispatch_us=6 handlers_us=4"


class Timing(unittest.TestCase):
    def test_join(self):
        data = [RETIRE.replace("pid=7", "pid=6"), ENCODE, CALLBACK, RETIRE, ENCODE.replace("ticket=8", "ticket=9")]
        report = analyze(data, callbacks=True, surfaces=1, draws=5)
        self.assertEqual(report["selected"], 1)
        self.assertEqual(report["skipped"]["incomplete"], 2)
        self.assertEqual(report["stats"]["encode.surface_us"]["p50"], 2)
        self.assertEqual(report["stats"]["retire.surface_us"]["p50"], 3)
        self.assertEqual(analyze(data, pid=6)["selected"], 1)
        self.assertEqual(analyze(data, draws=7)["selected"], 0)

    def test_reject(self):
        for item in (RETIRE, CALLBACK + " ticket=7", ENCODE[:-3]):
            with self.assertRaises(ValueError):
                analyze([RETIRE, item])


if __name__ == "__main__":
    unittest.main()
