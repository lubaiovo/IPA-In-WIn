"""Time just finish() for identical full demand logs, using the burst training cache."""
from pathlib import Path
import argparse
import hashlib
import re
import shutil
from statistics import median
import struct
import subprocess
import time


def read(data):
    assert data[:32] == hashlib.sha256(data[32:]).digest()
    words = list(struct.unpack("<%dQ" % ((len(data) - 32) // 8), data[32:]))
    at = 6
    sections = {}
    while at < len(words):
        n = words[at + 5]
        indices = range(at + 6, at + 6 + n)
        assert n and indices.stop <= len(words)
        times = [(words[i] >> 32) & 0xffffff for i in indices]
        assert times == sorted(times)
        sections[tuple(words[at:at+5])] = indices
        at += 6 + n
    return words, sections


parser = argparse.ArgumentParser(description=__doc__)
for name in ("train", "old", "new", "out"):
    parser.add_argument("--" + name, type=Path, required=True)
args = parser.parse_args()
args.out.mkdir(parents=True)
words, sections = read((args.train / "pages.timeline").read_bytes())
mask = 0xff000000ffffffff
# Same offsets in a different FPCR mode. Nothing can be prepublished,
# every on-demand location must be merged, and the old mode must survive.
expected = {}
for key, indices in sections.items():
    old = {words[i] & mask for i in indices}
    expected[key] = old | {x ^ (1 << 56) for x in old}
    for i in indices:
        words[i] ^= 1 << 56
payload = struct.pack("<%dQ" % len(words), *words)
history = hashlib.sha256(payload).digest() + payload
samples = {"old": [], "new": []}
for i in range(4):
    for label, exe in (("old", args.old), ("new", args.new)):
        folder = args.out / (label + str(i))
        folder.mkdir()
        shutil.copyfile(args.train / "pages.bin", folder / "pages.bin")
        file = folder / "pages.timeline"
        file.write_bytes(history)
        p = subprocess.run([exe, folder, "burst-on"], capture_output=True, timeout=120, creationflags=0x08000000)
        log = (p.stdout + p.stderr).decode("utf-8", "replace")
        (folder / "run.log").write_text(log, encoding="utf-8")
        assert p.returncode == 0 and "288006 of 288006 stored blocks used, 0 outdated" in log, log
        merged, indices = read(file.read_bytes())
        assert indices.keys() == expected.keys()
        for key, items in indices.items():
            assert len(items) == len(expected[key])
            assert {merged[j] & mask for j in items} == expected[key]
        samples[label].append(float(re.search(r"finish_ms=([\d.]+)", log)[1]))
for key, values in samples.items():
    print(key, values, "median_ms", median(values))
# A separate small check with matching entries on both sides of the
# logged time. A consumed slot must not break a later lookup.
small = args.train.parent / "small"
folder = args.out / "matches"
shutil.copytree(small, folder)
file = folder / "pages.timeline"
words, sections = read(file.read_bytes())
expected = {}
for key, items in sections.items():
    expected[key] = {words[j] & mask for j in items}
    for j in items:
        words[j] = (words[j] & mask) | (0 if key[0] == 1 and j < items.start + 64 else 0xffffff << 32)
payload = struct.pack("<%dQ" % len(words), *words)
file.write_bytes(hashlib.sha256(payload).digest() + payload)
p = subprocess.run([args.new, folder, "changed"], capture_output=True, timeout=120, creationflags=0x08000000)
assert p.returncode == 0
merged, entries = read(file.read_bytes())
assert entries.keys() == expected.keys()
for key, items in entries.items():
    assert len(items) == len(expected[key])
    assert {merged[j] & mask for j in items} == expected[key]
    if key[0] == 1:
        assert all(not (merged[j] & ~mask) for j in items[:64])
assert any(0 < ((entry >> 32) & 0xffffff) < 0xffffff for items in entries.values() for entry in (merged[j] for j in items))
print("overlap, order and FPCR checks passed")
