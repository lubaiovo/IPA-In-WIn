"""Check filtered sampling against the complete IPAPROF2 block index."""
import struct
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
from profile_report import Profile, classify


def words(*values):
    return struct.pack(f"<{len(values)}Q", *values)


def fixture():
    # Two processes both have a main thread. The worker emits the code
    # sampled on the first main thread, then reuses its address.
    return b"".join((
        b"IPAPROF2", words(3),
        words(1, 7, 101, 4), b"main",
        words(2, 7, 102, 6), b"worker",
        words(3, 9, 103, 4), b"main",
        words(3),
        words(0x1000, 64, 0xA000, 5, 2),
        words(0x2000, 64, 0xB000, 6, 1),
        words(0x1000, 64, 0xC000, 9, 2),
        words(4),
        words(7, 1, (3 << 32) | 1, 0x1004),
        words(8, 2, 1, 0x1008),
        words(10, 1, 1, 0x1004),
        words(11, 3, 1, 0x2000),
        words(0, 0)))


class FilterTest(unittest.TestCase):
    def test_selection_and_address_reuse(self):
        with tempfile.TemporaryDirectory() as tmp:
            file = Path(tmp) / "profile.bin"
            file.write_bytes(fixture())
            full = Profile(file)
            for opts, ids in [({"pid": 7}, {1, 2}), ({"thread_name": "main"}, {1, 3}),
                              ({"pid": 7, "thread_name": "main"}, {1})]:
                part = Profile(file, **opts)
                self.assertEqual(part.samples, [s for s in full.samples if s[1] in ids])
                self.assertEqual(part.blocks, [b for b in full.blocks if b[4] in ids])
                for time, _, frames, _ in part.samples:
                    self.assertEqual(classify(part, time, frames), classify(full, time, frames))
            self.assertEqual([classify(part, t, f)[2] for t, _, f, _ in part.samples], [0xA000, 0xC000])
            with self.assertRaises(ValueError):
                Profile(file, pid=9, thread_name="worker")


if __name__ == "__main__":
    unittest.main()
