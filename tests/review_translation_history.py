"""Review probes for the timeline. No IPA, window or shared cache."""
import argparse
import hashlib
from pathlib import Path
import re
import shutil
import statistics
import struct
import subprocess


def run(folder, mode):
    folder.mkdir(exist_ok=True)
    p = subprocess.run([args.exe, folder, mode], capture_output=True, creationflags=0x08000000, timeout=180)
    log = (p.stdout + p.stderr).decode("utf-8", "replace")
    (folder / (mode + ".log")).write_text(log, encoding="utf-8")
    assert not p.returncode, (mode, p.returncode, log)
    print(mode, log, flush=True)
    return log


def sections(path):
    raw = path.read_bytes()
    assert raw[:32] == hashlib.sha256(raw[32:]).digest()
    words = struct.unpack("<%dQ" % ((len(raw) - 32) // 8), raw[32:])
    assert words[0] == 0x3130454D49544150
    at = 6
    result = {}
    while at < len(words):
        key = words[at:at + 5]
        n = words[at + 5]
        values = words[at + 6:at + 6 + n]
        assert n == len(values) and key not in result
        assert len({x & 0xff000000ffffffff for x in values}) == n
        result[key] = n
        at += 6 + n
    return words[:6], result


def directed(root):
    run(root, "inputs")
    run(root / "aliases", "aliases")
    _, counts = sections(root / "aliases/pages.timeline")
    assert sorted(counts.values()) == [513, 1539], counts
    train = root / "small"
    run(train, "small")
    head, keys = sections(train / "pages.timeline")
    # The losing process uses another main ID. It must not replace the
    # owner's history even if it exits first. No guest application runs.
    pair = root / "pair"
    shutil.copytree(train, pair)
    saved = (pair / "pages.timeline").read_bytes()
    with subprocess.Popen([args.exe, pair, "hold"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, creationflags=0x08000000) as owner:
        try:
            while True:
                line = owner.stdout.readline()
                assert line
                if b"owner ready" in line:
                    break
            second = run(pair, "update")
            assert "in use by another process" in second
            assert (pair / "pages.timeline").read_bytes() == saved
        finally:
            out, err = owner.communicate(b"x", timeout=20)
        assert owner.returncode == 0, (out, err)
    abrupt = root / "abrupt"
    run(abrupt, "abrupt")
    assert not (abrupt / "pages.timeline").exists()
    changed = root / "changed"
    shutil.copytree(train, changed)
    log = run(changed, "changed")
    assert re.search(r"page=3 .*compiled=1 reads=[1-9]", log) and "1 outdated" in log
    # Make a full, correctly checksummed history of obsolete framework
    # sections that would sort before today's mapping keys.
    full = root / "full"
    shutil.copytree(train, full)
    data = struct.pack("<6Q", *head)
    for i in range(513):
        data += struct.pack("<7Q", 0, i + 1, 2 << 32, 0, 16384, 1, 0)
    (full / "pages.timeline").write_bytes(hashlib.sha256(data).digest() + data)
    (full / "pages.timeline.tmp").write_bytes(b"incomplete")
    run(full, "small")
    _, current = sections(full / "pages.timeline")
    assert keys.items() <= current.items() and len(current) <= 513
    assert not (full / "pages.timeline.tmp").exists()
    for mode in ("version", "checksum", "truncated", "oversize"):
        path = root / mode
        shutil.copytree(train, path)
        timeline = path / "pages.timeline"
        raw = bytearray(timeline.read_bytes())
        if mode == "version":
            raw[39] ^= 1
            raw[:32] = hashlib.sha256(raw[32:]).digest()
        elif mode == "checksum":
            raw[32 + 6 * 8 + 6 * 8] ^= 4
        elif mode == "truncated":
            del raw[-8:]
        else:
            raw += bytes(13 << 20)
        timeline.write_bytes(raw)
        log = run(path, mode)
        assert "first=-1" in log and "3078 of 3078 stored blocks used" in log
        assert sections(timeline)[1] == keys


def burst(root):
    train = root / "burst-train"
    run(train, "burst")
    rows = {"burst-off": [], "burst-on": []}
    for i in range(4):
        for mode in rows:
            folder = root / (mode + str(i))
            shutil.copytree(train, folder)
            log = run(folder, mode)
            assert "0 compiled," in log and "0 outdated" in log
            ms = re.search(r"burst_ms=([\d.]+) finish_ms=([\d.]+)", log)
            rows[mode].append(tuple(map(float, ms.groups())))
    for mode, values in rows.items():
        print(mode, values, "median", list(map(statistics.median, zip(*values))))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--exe", type=Path, default=Path(".build/pages-s1468/pages.exe"))
    args = parser.parse_args()
    args.out.mkdir(parents=True)
    directed(args.out)
    burst(args.out)
