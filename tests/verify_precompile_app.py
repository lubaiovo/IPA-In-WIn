"""Benchmark offline translation with local synthetic samples. Never use a device or application cache."""
import argparse
import ctypes
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import shutil
from statistics import median
import struct
import subprocess
import time

WIDE = "NativeWideOwn"
UI = "NativeWindowContents"
DONOR = "NativeWindowAnimation"
JIT = "NativeJitICache"


def records(path, at=32):
    """Format 07. Keep only locations with a usable guest hash."""
    data = path.read_bytes()
    assert struct.unpack_from("<Q", data)[0] == 0x3730434854414E49
    result = {}
    while at < len(data):
        h = struct.unpack_from("<14Q", data, at)
        assert h[0] == 0x3130474553435049
        at += 112 + h[3] + h[5] + h[7] * 16 + h[10] * 8
        for _ in range(h[11]):
            pc, digest, _, _, _, _, _, _, _, retired, delta = struct.unpack_from("<QQ8Ii", data, at)
            if not retired and digest:
                result[pc] = (digest, delta)
            at += 56
        at += 16 * (h[12] + h[13])
    assert at == len(data)
    return result


def cpu_ms(child):
    times = [ctypes.c_uint64() for _ in range(4)]
    assert ctypes.windll.kernel32.GetProcessTimes(ctypes.c_void_p(int(child._handle)),
                                                 *(ctypes.byref(t) for t in times))
    return (times[2].value + times[3].value) / 10000


def bundle_id(app):
    return plistlib.loads((app / "Info.plist").read_bytes())["CFBundleIdentifier"]


def run(name, folder, phase, compare=False):
    app = out / (name + ".app")
    client = bundle_id(app)
    ui = name in (UI, DONOR)
    install = phase.startswith("install")
    folder.mkdir(parents=True, exist_ok=True)
    cache = folder / "cache"
    path = cache / "translations" / (client + ".bin")
    frame = folder / (phase + ".bmp")
    args = [opts.runner]
    if ui:
        args += [build / "native-guest/s587/SceneHost.app", "--client-app", app,
                 "--launchd-service", "com.apple.frontboard.systemappservices",
                 "--shim", build / "native-guest/IPAShim-s587.dylib",
                 "--static-trust-cache", build / "native/Release/StaticTrustCache.img4",
                 "--cryptex-trust-cache", build / "native/Release/cryptex.trustcache"]
        if not install:
            args += ["--hidden-window", "--frame-summary", "--diag-env", "IPA_GPU_WINDOWS=0", "--capture-frame", frame]
    else:
        args.append(app)
    args += ["--dyld-cache", build / "dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e",
             "--mute-audio", "--fast-faults", "--host-cache", cache, "--device-state", folder / "device"]
    if install:
        args += ["--precompile-app"]
    else:
        args += ["--dyld-start", "--exec-timeout-ms", "8000" if ui else "100000"]
        if ui:
            args += ["--", client]
    env = dict(os.environ, TEMP=str(out), TMP=str(out))
    if compare:
        env["IPA_COMPARE_INSTALL"] = "1"
    then = time.perf_counter()
    with subprocess.Popen(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          creationflags=subprocess.CREATE_NO_WINDOW, env=env) as child:
        log = child.communicate(timeout=180)[0].decode("utf8", "replace")
        wall = (time.perf_counter() - then) * 1000
        cpu = cpu_ms(child)
    (folder / (phase + ".txt")).write_text(log, encoding="utf8")
    row = dict(case=str(folder.relative_to(out)), phase=phase, ms=round(wall, 1), cpu_ms=round(cpu, 1),
               cores=round(cpu / wall, 2), bytes=path.stat().st_size if path.exists() else 0)
    if install:
        assert child.returncode == 0 and "[exec]" not in log and not (folder / "device").exists(), log[-1200:]
        assert not compare or "demand identical" in log
        row["blocks"] = len(records(path))
    else:
        if ui:
            found = re.search(r"\[frame-first\] source=UIWindow .*?runner_start_to_accept_us=(\d+)", log)
            assert found and frame.exists() and child.returncode in (0, 124), log[-1200:]
            row["frame"] = int(found[1]) / 1000
            row["sha"] = hashlib.sha256(frame.read_bytes()).hexdigest()
        elif name == WIDE:
            assert "check 31ffdf3b090840c" in log and child.returncode == 0, log[-1000:]
        else:
            assert "JIT alias rewrites visible after icache invalidation: 48 rounds" in log and child.returncode == 0, log[-1000:]
        stats = next(line for line in log.splitlines() if "stored blocks used" in line and f"({client})" in line)
        values = re.search(r"(\d+) compiled, (\d+) of (\d+) stored blocks used, (\d+) outdated", stats)
        row.update(zip(("compiled", "used", "loaded", "outdated"), map(int, values.groups())))
    print(row, flush=True)
    with (out / "data.jsonl").open("a", encoding="utf8") as f:
        print(json.dumps(row), file=f)
    return path, row


def bench(name):
    times = {}
    frame_hashes = set()
    for i in range(4):
        case = out / f"{name}-{i}"
        choices = ["cold", "prepared"] + (["shared"] if name == UI else [])
        for choice in choices[i % len(choices):] + choices[:i % len(choices)]:
            folder = case / choice
            if choice == "cold":
                path, row = run(name, folder, "cold")
                cold = records(path)
                _, hot = run(name, folder, "hot")
                times.setdefault("hot", []).append(hot.get("frame", hot["ms"]))
            else:
                if choice == "shared":
                    hints = out / "donor/cache/translations/system-code"
                    shutil.copytree(hints, folder / "cache/translations/system-code")
                path, offline = run(name, folder, "install")
                times.setdefault("install-" + choice, []).append(offline["ms"])
                installed = records(path)
                _, row = run(name, folder, choice)
                overlap = records(path, offline["bytes"]).keys() & installed.keys()
                print(case, choice, "previously stored PCs recompiled", len(overlap), flush=True)
                assert row["loaded"] == offline["blocks"] and not row["outdated"] and not overlap
                if choice == "prepared":
                    prepared = installed
            if name == UI:
                frame_hashes.add(row["sha"])
                if choice == "cold":
                    frame_hashes.add(hot["sha"])
            times.setdefault(choice, []).append(row.get("frame", row["ms"]))
        # Main image at 4 GiB, disk dyld outside the sample's __TEXT.
        app = {pc: h for pc, h in cold.items() if 0x100000000 <= (pc & ((1 << 56) - 1)) < 0x101000000}
        both = app.keys() & prepared.keys()
        assert app and len(both) == len(app) and all(app[pc] == prepared[pc] for pc in both)
        print(case, "main matched / requested", len(both), len(app), flush=True)
        if name == UI:
            shim = {pc: h for pc, h in cold.items() if 0x2a4000000 <= (pc & ((1 << 56) - 1)) < 0x2d4000000}
            print(case, "mapped library matches / requested", len(shim.keys() & prepared.keys()), len(shim), flush=True)
    assert len(frame_hashes) <= 1, frame_hashes
    print(name, {k: median(v) for k, v in times.items()}, flush=True)


def metadata_library():
    # Independent RETs reachable *only* through each kind of metadata.
    image = bytearray(65536)
    targets = [0x4000 + 4 * i for i in range(8)]
    struct.pack_into("<8I", image, targets[0], *([0xd65f03c0] * 8))
    sections = []
    def section(name, pos, payload, flags=0):
        image[pos:pos + len(payload)] = payload
        sections.append(struct.pack("<16s16sQQ8I", name, b"__TEXT", pos, len(payload), pos, 2, 0, 0, flags, 0, 0, 0))
    section(b"__text", 0x4000, image[0x4000:0x4020], 0x80000400)
    section(b"__init_offsets", 0x5000, struct.pack("<I", targets[0]), 0x16)
    section(b"__mod_init_func", 0x5010, struct.pack("<Q", targets[1]), 9)
    section(b"__objc_methlist", 0x5020, struct.pack("<IIIIi", 0x8000000c, 1, 0, 0, targets[2] - 0x5030))
    section(b"__objc_const", 0x5040, struct.pack("<IIQQQ", 24, 1, 0, 0, targets[3]))
    section(b"__swift5_replace", 0x5060, struct.pack("<i", targets[4] - 0x5060))
    image[0x6000:0x6004] = bytes([0x94, 0x80, 1, 0])  # targets[5], ULEB
    struct.pack_into("<IBBHQ", image, 0x6010, 0, 0x0e, 1, 0, targets[6])
    image[0x6020:0x602b] = bytes([0, 1, 97, 0, 5, 4, 0, 0x9c, 0x80, 1, 0])  # targets[7], trie
    commands = (struct.pack("<II16s4Q4I", 0x19, 72 + len(sections) * 80, b"__TEXT", 0, 65536,
                            0, 65536, 5, 5, len(sections), 0) + b"".join(sections)
                + struct.pack("<4I", 0x26, 16, 0x6000, 4) + struct.pack("<6I", 2, 24, 0x6010, 1, 0, 0)
                + struct.pack("<4I", 0x80000033, 16, 0x6020, 11))
    struct.pack_into("<8I", image, 0, 0xfeedfacf, 0x0100000c, 0, 6, 4, len(commands), 0, 0)
    image[32:32 + len(commands)] = commands
    return image, targets


def replace_test():
    # At the entry PC of a different program, put a function reached
    # exclusively via a data pointer. Its stored BRK must never run.
    app = out / (JIT + ".app")
    exe = app / JIT
    actual = exe.read_bytes()
    at = 32
    for _ in range(struct.unpack_from("<I", actual, 16)[0]):
        cmd, size = struct.unpack_from("<II", actual, at)
        if cmd == 0x80000028:
            entry = struct.unpack_from("<Q", actual, at + 8)[0]
            break
        at += size
    else:
        raise AssertionError("no LC_MAIN")
    base = 1 << 32
    length = (entry + 0x4000) & ~0x3fff
    assert entry > 0x1000

    def segment(name, addr, prot, section, offset, size, flags):
        n = length if not addr else 16384
        return (struct.pack("<II16s4Q4I", 0x19, 152, name, base + addr, n, addr, n, prot, prot, 1, 0)
                + struct.pack("<16s16sQQ8I", section, name, base + offset, size, offset, 2, 0, 0, flags, 0, 0, 0))
    commands = (segment(b"__TEXT", 0, 5, b"__text", entry, 4, 0x80000400)
                + segment(b"__DATA_CONST", length, 1, b"__const", length, 8, 0))
    header = struct.pack("<8I", 0xfeedfacf, 0x0100000c, 0, 2, 2, len(commands), 0, 0)
    image = bytearray(length + 16384)
    image[:32 + len(commands)] = header + commands
    struct.pack_into("<I", image, entry, 0xd4200000)
    struct.pack_into("<Q", image, length, base + entry)
    folder = out / "replacement"
    framework = app / "Frameworks/Metadata.framework/Metadata"
    framework.parent.mkdir(parents=True)
    dylib, targets = metadata_library()
    framework.write_bytes(dylib)
    try:
        exe.write_bytes(image)
        path, _ = run(JIT, folder, "install", compare=True)
        log = (folder / "install.txt").read_text(encoding="utf8")
        slide = int(re.search(r"Metadata base=(0x[0-9a-f]+)", log)[1], 16)
        assert set(records(path)) == {base + entry} | {slide + pc for pc in targets}
    finally:
        exe.write_bytes(actual)
        framework.unlink()
    _, row = run(JIT, folder, "replacement")
    assert row["outdated"] == 1 and row["used"] == 0


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True, help="new scratch directory")
    parser.add_argument("--build", type=Path, required=True, help="read-only firmware and native samples (.build)")
    parser.add_argument("--wide", type=Path, help="NativeWideOwn.app, for the cases wide and all")
    parser.add_argument("--case", choices=["check", "wide", "ui", "all"], default="all")
    opts = parser.parse_args()
    if opts.case in ("wide", "all") and not opts.wide:
        parser.error("--wide is needed")
    out = opts.out.resolve()
    build = opts.build.resolve()
    out.mkdir(parents=True)
    for sample in (WIDE, UI, JIT, DONOR):
        source = opts.wide if sample == WIDE else build / "native-tests/signed" / (sample + ".app")
        shutil.copytree(source, out / (sample + ".app"))
    ctypes.windll.kernel32.SetErrorMode(3)
    if opts.case in ("check", "all"):
        replace_test()
        run(WIDE, out / "compare", "install", compare=True)
    if opts.case in ("wide", "all"):
        bench(WIDE)
    if opts.case in ("ui", "all"):
        run(DONOR, out / "donor", "donor")
        bench(UI)
        # A separate, untimed replay with real FPCR descriptors and the
        # same system locations. Never include this in startup medians.
        folder = out / "compare-ui"
        shutil.copytree(out / "donor/cache/translations/system-code", folder / "cache/translations/system-code")
        run(UI, folder, "install-compare", compare=True)
