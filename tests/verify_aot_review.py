"""Targeted --precompile-app review. Only synthetic Mach-O files and NativeJitICache."""
import argparse
import ctypes
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import time

import verify_precompile_app as aot


BASE = 1 << 32
RET = 0xd65f03c0


def program(pc, words, repeats=0):
    size = (pc + 4 * len(words) + 16383) & ~16383
    data = bytearray(size + 8 * repeats)
    commands = struct.pack("<II16s4Q4I", 0x19, 152, b"__TEXT", BASE, size, 0, size, 5, 5, 1, 0)
    commands += struct.pack("<16s16sQQ8I", b"__text", b"__TEXT", BASE + pc, len(words)*4,
                            pc, 2, 0, 0, 0x80000400, 0, 0, 0)
    commands += struct.pack("<IIQQ", 0x80000028, 24, pc, 0)
    if repeats:
        n = 8 * repeats
        commands += struct.pack("<II16s4Q4I", 0x19, 152, b"__DATA_CONST", BASE + size, n, size, n, 1, 1, 1, 0)
        commands += struct.pack("<16s16sQQ8I", b"__const", b"__DATA_CONST", BASE + size, n,
                                size, 3, 0, 0, 0, 0, 0, 0)
        data[size:] = struct.pack("<Q", BASE + pc) * repeats
    struct.pack_into("<8I", data, 0, 0xfeedfacf, 0x0100000c, 0, 2, 2 + bool(repeats), len(commands), 0, 0)
    data[32:32+len(commands)] = commands
    struct.pack_into(f"<{len(words)}I", data, pc, *words)
    return data


def fixtures():
    image, targets = aot.metadata_library()
    count, length = struct.unpack_from("<II", image, 16)
    struct.pack_into("<II", image, 16, count+1, length+16)
    struct.pack_into("<4I", image, 32+length, 0x29, 16, 0x6030, 8)
    # Swift relative hint at 0x5060 points to embedded data that looks like RET.
    struct.pack_into("<IHH", image, 0x6030, targets[4]+1, 1, 1)
    # Only two bytes remain in __text at targets[7].
    struct.pack_into("<Q", image, 32+72+40, 30)
    high, _ = aot.metadata_library()
    struct.pack_into("<Q", high, 32+24, 0x5000000000)
    return image, high, targets


def entry(original):
    at = 32
    for _ in range(struct.unpack_from("<I", original, 16)[0]):
        cmd, length = struct.unpack_from("<II", original, at)
        if cmd == 0x80000028:
            return struct.unpack_from("<Q", original, at+8)[0]
        at += length
    raise AssertionError("missing LC_MAIN")


def review():
    aot.out.mkdir(parents=True)
    app = aot.out / (aot.JIT + ".app")
    shutil.copytree(aot.build / "native-tests/signed" / app.name, app)
    exe = app / aot.JIT
    original = exe.read_bytes()
    pc = entry(original)
    first, second = struct.unpack_from("<II", original, pc)
    print("entry", hex(pc), hex(first), hex(second))
    exe.write_bytes(program(pc, [RET]))
    libs = app / "Frameworks"
    libs.mkdir(exist_ok=True)
    image, high, targets = fixtures()
    (libs / "Z.dylib").write_bytes(image)
    folder = aot.out / "probe"
    cache = folder / "cache"
    path = cache / "translations" / (aot.bundle_id(app) + ".bin")

    def install(label, expected=0):
        while aot.LOCK.exists():
            time.sleep(125)
        args = [aot.opts.runner, app, "--precompile-app", "--dyld-cache",
                aot.build / "dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e",
                "--host-cache", cache, "--mute-audio", "--fast-faults"]
        r = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=90,
                           creationflags=subprocess.CREATE_NO_WINDOW,
                           env=dict(os.environ, TEMP=str(aot.out), TMP=str(aot.out)))
        log = r.stdout.decode("utf8", "replace")
        (aot.out / (label + ".log")).write_text(log, encoding="utf8")
        assert r.returncode == expected and "[exec]" not in log, log[-1500:]
        print(label, *[line for line in log.splitlines() if line.startswith(("[install]", "[translations]"))])
        return log

    def address(log):
        return int(re.search(r"Z.dylib base=(0x[0-9a-f]+)", log)[1], 16)

    old = aot.opts.baseline
    slide = address(install("first"))
    full = path.read_bytes()
    wanted = {BASE + pc} | {slide + t for t in targets if old or t not in (targets[4], targets[7])}
    assert set(aot.records(path)) == wanted
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.CreateFileW.restype = ctypes.c_void_p
    lock = str(path) + ".lock"
    handle = kernel.CreateFileW(lock, 0x40000000, 0, None, 2, 0x04000000, None)
    assert handle != ctypes.c_void_p(-1).value, ctypes.get_last_error()
    try:
        log = install("busy", 4)
        assert ("candidates=" in log) == old and ("[translations] loaded" in log) == old
        assert path.read_bytes() == full
    finally:
        assert kernel.CloseHandle(ctypes.c_void_p(handle))
    # Mimic a terminated append with a prefix of the segment header.
    path.write_bytes(full + full[32:55])
    install("resume")
    print("unusable tail", path.stat().st_size - len(full))
    assert path.read_bytes() == (full + full[32:55] if old else full)
    # Deny the append while allowing Load. The verified prefix must
    # survive a write-open failure. This is not a disk-full simulation.
    exe.write_bytes(program(pc, [0xd503201f, RET]))
    handle = kernel.CreateFileW(str(path), 0x80000000, 5, None, 3, 0x80, None)
    assert handle != ctypes.c_void_p(-1).value, ctypes.get_last_error()
    try:
        assert "incomplete" in install("denied", 4)
        assert path.read_bytes().startswith(full)
    finally:
        assert kernel.CloseHandle(ctypes.c_void_p(handle))
    exe.write_bytes(program(pc, [RET]))
    (libs / "A.dylib").write_bytes(high)
    assert (address(install("reserve")) != slide) == old
    exe.write_bytes(program(pc, [RET], 3 << 20))
    log = install("duplicates")
    z = next(line for line in log.splitlines() if "Z.dylib base=" in line)
    assert ("candidates=0" in z) == old
    assert ("Z.dylib base=" in log)
    assert ("Z.dylib base=" in log)
    # FAT32 main uses the first acceptable slice. FAT64 library prefers
    # arm64e; each choice is observable in a different entry location.
    def fat(first_slice, second_slice, wide):
        struct.pack_into("<I", second_slice, 8, 2)
        header = struct.pack(">II", 0xcafebabf if wide else 0xcafebabe, 2)
        for sub, off, length in [(0, 16384, len(first_slice)), (2, 16384 + len(first_slice), len(second_slice))]:
            header += (struct.pack(">IIQQII", 0x100000c, sub, off, length, 14, 0) if wide
                       else struct.pack(">5I", 0x100000c, sub, off, length, 14))
        return header.ljust(16384, b"\0") + first_slice + second_slice

    exe.write_bytes(fat(program(pc, [RET]), program(pc+4, [RET]), False))
    second_lib = bytearray(image)
    struct.pack_into("<I", second_lib, 0x5000, targets[1])
    (libs / "Z.dylib").write_bytes(fat(image, second_lib, True))
    if not old:
        for magic in (0xcafebabe, 0xcafebabf):
            (libs / f"short-{magic:x}.dylib").write_bytes(struct.pack(">4I", magic, 1, 0x100000c, 2))
    cache = aot.out / "fat/cache"
    path = cache / "translations" / (aot.bundle_id(app) + ".bin")
    fat_log = install("fat")
    offset = address(fat_log)
    locations = aot.records(path)
    assert BASE + pc in locations and BASE + pc+4 not in locations
    assert offset + targets[0] not in locations and offset + targets[1] in locations
    if not old:
        assert fat_log.count("no arm64 slice") == 2
        for magic in (0xcafebabe, 0xcafebabf):
            (libs / f"short-{magic:x}.dylib").unlink()
    (libs / "Z.dylib").write_bytes(image)
    # Change only the second instruction at the real sample's entry.
    assert second != 0xd4200000
    exe.write_bytes(program(pc, [first, 0xd4200000]))
    folder = aot.out / "second-word"
    saved, _ = aot.run(aot.JIT, folder, "install-compare", compare=True)
    assert BASE + pc in aot.records(saved)
    exe.write_bytes(original)
    _, row = aot.run(aot.JIT, folder, "run")
    assert row["outdated"] == 1 and row["used"] == 0
    # Reverse the lock order. A foreground runner must still start from
    # the snapshot, and must not write the installer's file.
    snapshot = saved.read_bytes()
    handle = kernel.CreateFileW(str(saved) + ".lock", 0x40000000, 0, None, 2, 0x04000000, None)
    assert handle != ctypes.c_void_p(-1).value, ctypes.get_last_error()
    try:
        _, row = aot.run(aot.JIT, folder, "readonly")
        assert row["used"] and saved.read_bytes() == snapshot
        assert "in use by another process" in (folder / "readonly.txt").read_text(encoding="utf8")
    finally:
        assert kernel.CloseHandle(ctypes.c_void_p(handle))


def extra():
    app = aot.out / (aot.JIT + ".app")
    exe = app / aot.JIT
    sample = aot.out / "second-word/cache/translations" / (aot.bundle_id(app) + ".bin")
    pc = next(x for x in aot.records(sample) if 0x180000000 <= x < 0x280000000)
    mode = pc | (1 << 59)
    folder = aot.out / "interrupt"
    cache = folder / "cache"
    path = cache / "translations" / sample.name
    hints = path.parent / "system-code"
    hints.mkdir(parents=True)
    # One duplicate, one truly shared FPCR variant, one invalid single step.
    for name, words in (("a", [pc, pc, mode, mode | (1 << 57)]), ("b", [mode, mode | (1 << 57)])):
        (hints / (name + ".locations")).write_bytes(struct.pack(f"<{len(words)}Q", *words))
    original = exe.read_bytes()
    old = aot.opts.baseline
    try:
        exe.write_bytes(program(0x4000, [RET]))
        saved, _ = aot.run(aot.JIT, folder, "install-system", compare=True)
        hits = {x for x in aot.records(saved) if (x & ((1 << 56)-1)) == pc}
        print("system keys", [hex(x) for x in sorted(hits)])
        assert hits == ({pc, mode} if old else {mode})
        prior = bytearray(path.read_bytes())
        prior[8] ^= 1  # a different translator, otherwise intact
        path.write_bytes(prior)
        count = 131072
        data = program(0x4000, [RET] * count)
        # ULEB 0x4000 followed by 4-byte deltas.
        table = bytes([128,128,1]) + bytes([4]) * (count-1) + bytes([0])
        struct.pack_into("<II", data, 16, 3, 192)
        struct.pack_into("<4I", data, 32+176, 0x26, 16, len(data), len(table))
        exe.write_bytes(data + table)
        while aot.LOCK.exists():
            time.sleep(125)
        args = [aot.opts.runner, app, "--precompile-app", "--dyld-cache",
                aot.build / "dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e",
                "--host-cache", cache, "--mute-audio", "--fast-faults"]
        with subprocess.Popen(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                              creationflags=subprocess.CREATE_NO_WINDOW,
                              env=dict(os.environ, TEMP=str(aot.out), TMP=str(aot.out))) as child:
            deadline = time.monotonic() + 60
            try:
                while time.monotonic() < deadline and child.poll() is None:
                    try:
                        if path.stat().st_size > len(prior):
                            with path.open("rb") as f:
                                h = struct.unpack_from("<14Q", f.read(144), 32)
                                end = 144+h[3]+h[5]+16*h[7]+8*h[10]+56*h[11]+16*(h[12]+h[13])
                                if path.stat().st_size >= end:
                                    child.kill()
                                    break
                    except (OSError, struct.error):
                        pass
                    time.sleep(0.005)
                else:
                    raise AssertionError("missed first checkpoint")
            finally:
                if child.poll() is None:
                    child.kill()
                log = child.communicate(timeout=10)[0]
                (folder / "interrupted.txt").write_bytes(log)
        # Windows may still be closing file handles after the process
        # handle is signalled. Observe release without touching the lock.
        start = time.monotonic()
        while Path(str(path) + ".lock").exists() and time.monotonic()-start < 5:
            time.sleep(0.005)
        print("lock disappearance after wait (ms)", round(1000*(time.monotonic()-start), 1))
        assert not Path(str(path) + ".lock").exists()
        previous = Path(str(path) + ".previous")
        assert previous.exists() != old
        if not old:
            assert previous.read_bytes() == prior
        prefix = path.read_bytes()[:end]
        print("interrupted", h[11], "blocks, prior preserved", previous.exists())
        aot.run(aot.JIT, folder, "install-resume")
        assert path.read_bytes().startswith(prefix)
        entries = aot.records(path)
        assert all(BASE + 0x4000 + 4*i in entries for i in range(count))
        assert not Path(str(path) + ".lock").exists()
    finally:
        for retry in range(100):
            try:
                exe.write_bytes(original)
                break
            except PermissionError:
                if retry == 99:
                    raise
                time.sleep(0.05)


def leaf():
    # The only root is BL -8. Change the inlined leaf, keeping both
    # caller words unchanged. Reusing the old caller would be wrong.
    app = aot.out / (aot.JIT + ".app")
    exe = app / aot.JIT
    original = exe.read_bytes()
    folder = aot.out / "inline"
    before = None
    try:
        for i in (1, 2):
            data = program(0x4000, [0x52800000 | (i << 5), RET, 0x97fffffe, RET])
            struct.pack_into("<Q", data, 32 + 152 + 8, 0x4008)
            exe.write_bytes(data)
            saved, _ = aot.run(aot.JIT, folder, f"install-leaf{i}", compare=i == 1)
            digest, delta = aot.records(saved)[BASE + 0x4008]
            print("inline", hex(digest), delta)
            assert delta == -8 and digest != before
            before = digest
    finally:
        exe.write_bytes(original)


def fallback():
    app = aot.out / (aot.JIT + ".app")
    exe = app / aot.JIT
    original = exe.read_bytes()
    pc = entry(original)
    folder = aot.out / "fallback"
    folder.mkdir()
    args = [aot.opts.runner, app, "--dyld-cache",
            aot.build / "dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e",
            "--host-cache", folder / "cache", "--mute-audio", "--fast-faults"]
    try:
        for installing in (True, False):
            if installing:
                exe.write_bytes(program(pc, [0xffffffff, 0xffffffff, RET]))
                flags = ["--precompile-app"]
            else:
                actual = bytearray(original)
                struct.pack_into("<I", actual, pc, 0xffffffff)
                exe.write_bytes(actual)
                flags = ["--dyld-start", "--exec-timeout-ms", "8000", "--device-state", folder / "device"]
            while aot.LOCK.exists():
                time.sleep(125)
            r = subprocess.run(args + flags, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=40,
                               creationflags=subprocess.CREATE_NO_WINDOW,
                               env=dict(os.environ, TEMP=str(aot.out), TMP=str(aot.out)))
            log = r.stdout.decode("utf8", "replace")
            (folder / ("install.log" if installing else "run.log")).write_text(log, encoding="utf8")
            print(r.returncode, [line for line in log.splitlines() if "stopped:" in line or "images=" in line])
            if installing:
                assert r.returncode == 0, log[-1200:]
            else:
                count = 2 if aot.opts.baseline else 1
                assert r.returncode == 134 and f"0xffffffff, {count} instruction(s)" in log, log[-1200:]
    finally:
        exe.write_bytes(original)

if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", type=Path, required=True)
    parser.add_argument("--build", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--baseline", action="store_true")
    aot.opts = parser.parse_args()
    aot.out, aot.build = aot.opts.out.resolve(), aot.opts.build.resolve()
    review()
    extra()
    leaf()
    fallback()
