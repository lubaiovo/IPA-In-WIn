"""Generate, train and time a BL/RET page benchmark. Use a fresh local output directory."""
import argparse
import hashlib
from pathlib import Path
import re
import shutil
import statistics
import struct
import subprocess


def run(exe, folder, mode, name):
    p = subprocess.run([exe, folder, mode], capture_output=True, creationflags=0x08000000, timeout=180)
    log = (p.stdout + p.stderr).decode("utf-8", "replace")
    (folder / (name + ".log")).write_text(log, encoding="utf-8")
    if p.returncode:
        raise RuntimeError((name, p.returncode, log))
    rows = re.findall(r"page=(\d+) ms=([\d.]+) verify=(\d+) compiled=(\d+) reads=(\d+)", log)
    assert len(rows) == 6, log
    ms = [float(row[1]) for row in rows]
    checks = [int(row[2]) for row in rows]
    compiled = [int(row[3]) for row in rows]
    reads = [int(row[4]) for row in rows]
    print(name, ms, "verify", checks, "compiled", compiled, "reads", reads, flush=True)
    if mode == "run":
        assert not any(compiled), log
    return ms, checks, reads, log


def profile(path):
    data = path.read_bytes()
    assert data[:32] == hashlib.sha256(data[32:]).digest()
    words = list(struct.unpack("<%dQ" % (len(data) // 8 - 4), data[32:]))
    assert words[0] == 0x3130454D49544150
    at = 6
    counts = []
    while at < len(words):
        n = words[at + 5]
        counts.append(n)
        entries = words[at + 6:at + 6 + n]
        times = [(entry >> 32) & 0xffffff for entry in entries]
        assert len(entries) == n and times == sorted(times)
        print("section", words[at], n, "ms", times[0], times[-1])
        at += 6 + n
    assert len(counts) == 2
    return words, sum(counts)


def directed(baseline, candidate, output):
    legacy = output / "system"
    legacy.mkdir()
    run(baseline, legacy, "system", "old")
    assert (legacy / "system-code/pages.locations").stat().st_size == 3 * 513 * 8
    _, checks, reads, _ = run(candidate, legacy, "system", "migrate")
    assert sum(checks[:3]) == 3 * 513 and all(reads[3:])
    training = output / "small"
    training.mkdir()
    run(candidate, training, "small", "train")
    words, count = profile(training / "pages.timeline")
    assert count == 6 * 513
    for mode in ("update", "library", "corrupt", "order", "slide", "retire"):
        folder = output / mode
        shutil.copytree(training, folder)
        path = folder / "pages.timeline"
        if mode == "corrupt":
            path.write_bytes(path.read_bytes()[:-8])
        if mode == "order":
            # The last page of main comes first, opposite to .bin order.
            reordered = words.copy()
            assert words[6] == 1 and words[11] == 3 * 513
            reordered[12:12 + 3 * 513] = [(entry & 0xffffffff) | (i << 32)
                                         for i, entry in enumerate(reversed(words[12:12 + 3 * 513]))]
            payload = struct.pack("<%dQ" % len(words), *reordered)
            path.write_bytes(hashlib.sha256(payload).digest() + payload)
        _, checks, reads, log = run(candidate, folder, mode, mode)
        if mode in ("update", "corrupt"):
            assert not any(reads) and sum(checks) == count
        if mode == "library":
            assert reads[2] and not any(reads[3:])
        if mode == "order":
            assert "first=2" in log and sum(checks) == 0
        if mode == "slide":
            # First visit at a new base has to emit new host code. Keep
            # the original offsets with both bases now present in .bin.
            assert not any(reads[3:]) and "1539 compiled" in log
            shutil.copyfile(training / path.name, path)
            _, checks, reads, _ = run(candidate, folder, mode, "rebased")
            assert all(reads[3:]) and not any(checks[3:])
        if mode == "retire":
            # Compiled again: what the worker had published by then, and the
            # block it was reading. The invalidation leaves the others of the
            # page stored, and each is compared again before it runs.
            assert reads[3] and checks[3] == 513 - reads[3]


def benchmark(baseline, candidate, output):
    training = output / "train"
    training.mkdir()
    _, _, _, log = run(candidate, training, "train", "train")
    identity = re.search(r"identity=\w+", log)[0]
    _, count = profile(training / "pages.timeline")
    assert count == 608198
    totals = {"old": [], "new": []}
    for i in range(4):
        for variant, exe in (("old", baseline), ("new", candidate)):
            name = variant + str(i + 1)
            folder = output / name
            shutil.copytree(training, folder)
            ms, checks, reads, log = run(exe, folder, "run", name)
            assert identity in log and ("loaded: %d blocks" % count) in log
            totals[variant].append(ms + [sum(ms[1:]), sum(checks[1:]), sum(reads[1:])])
    for variant, rows in totals.items():
        print(variant, "medians [startup, pages 1..5, sum 1..5, verified 1..5, background reads 1..5]",
              [round(statistics.median(col), 4) for col in zip(*rows)])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--baseline", type=Path, default=Path(".build/pages-s847/pages.exe"))
    parser.add_argument("--candidate", type=Path, default=Path(".build/pages-s849/pages.exe"))
    parser.add_argument("--only", choices=("directed", "benchmark"))
    args = parser.parse_args()
    args.out.mkdir(parents=True)
    if args.only != "benchmark":
        directed(args.baseline, args.candidate, args.out)
    if args.only != "directed":
        benchmark(args.baseline, args.candidate, args.out)
