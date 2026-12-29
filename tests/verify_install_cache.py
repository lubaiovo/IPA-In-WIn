"""Product checks on disposable, synthetic .app directories only. See REPORT.md."""
import argparse
import os
from pathlib import Path
import plistlib
import re
import shutil
import statistics
import struct
import subprocess
import time
import verify_precompile_app as t

LOCK = os.environ.get("IPA_QUIET_LOCK")  # a directory that exists while a full regression has the machine
SURVEY = "NativeFrameworkSurvey"  # signed, with entitlements (verify_frameworks.py)


def wait():
    while LOCK and Path(LOCK).exists():
        time.sleep(120)


def app(name):
    root = t.out / (name + ".app")
    root.mkdir()
    (root / "Info.plist").write_bytes(plistlib.dumps(dict(CFBundleExecutable=name, CFBundleName=name,
        CFBundleIdentifier="dev.ipaworkbench.native." + name.lower(), CFBundleVersion="1")))
    return root


def large():
    # 245760 256-byte functions. 21 repetitions of EOR, ADD, ROR and a RET.
    root = app("Large")
    size = 60 << 20
    start = 0x4000
    body = struct.pack("<64I", *([0xca020020, 0x8b000043, 0x93c33461] * 21 + [0xd65f03c0]))
    count = size // len(body)
    deltas = b"\x80\x80\x01" + b"\x80\x02" * (count - 1) + b"\0"
    base = 1 << 32
    seg = struct.pack("<II16s4Q4I", 25, 152, b"__TEXT", base, start + size, 0, start + size, 5, 5, 1, 0)
    sec = struct.pack("<16s16sQQ8I", b"__text", b"__TEXT", base + start, size, start, 2, 0, 0, 0x80000400, 0, 0, 0)
    commands = seg + sec + struct.pack("<IIQQ4I", 0x80000028, 24, start, 0, 38, 16, start + size, len(deltas))
    header = struct.pack("<8I", 0xfeedfacf, 0x0100000c, 0, 2, 3, len(commands), 0, 0)
    (root / "Large").write_bytes((header + commands).ljust(start, b"\0") + body * count + deltas)
    times = {"old": [], "new": []}
    current = t.opts.runner
    for i in range(4):
        for name in (["old", "new"] if i % 2 == 0 else ["new", "old"]):
            t.opts.runner = current if name == "new" else t.opts.old
            folder = t.out / f"{name}-{i}"
            path, row = t.run("Large", folder, "install")
            assert row["blocks"] == count, row
            times[name].append(row["ms"])
            # Avoid retaining eight identical large caches.
            path.unlink()
    print({k: statistics.median(v) for k, v in times.items()})


def ui():
    times = {"cold": [], "prepared": []}
    hashes = set()
    for i in range(4):
        for phase in (["cold", "prepared"] if i % 2 == 0 else ["prepared", "cold"]):
            folder = t.out / f"{phase}-{i}"
            if phase == "prepared":
                _, install = t.run(t.UI, folder, "install")
            _, row = t.run(t.UI, folder, phase)
            if phase == "prepared":
                assert row["loaded"] == install["blocks"] and row["used"] and not row["outdated"]
            hashes.add(row["sha"])
            times[phase].append(row["frame"])
    assert len(hashes) == 1
    print({k: statistics.median(v) for k, v in times.items()})


def cache(root, folder):
    return folder / "cache/translations" / (t.bundle_id(root) + ".bin")


def args(root, folder):
    return [t.opts.runner, root, "--dyld-cache", t.build / "dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e",
            "--fast-faults", "--mute-audio", "--host-cache", folder / "cache", "--device-state", folder / "device"]


def invoke(command, rc):
    wait()
    start = time.perf_counter()
    result = subprocess.run(command, capture_output=True, timeout=120, creationflags=subprocess.CREATE_NO_WINDOW)
    ms = round(1000 * (time.perf_counter() - start), 2)
    log = (result.stdout + result.stderr).decode("utf8", "replace")
    assert result.returncode == rc, (result.returncode, log[-1500:])
    if "--check" in command:
        print("check", rc, ms, "ms", log.strip(), flush=True)
        assert "[cache]" not in log and "[translations]" not in log and "[exec]" not in log
    return log


def scene_check(root, folder):
    command = args(root, folder)
    command[1:2] = [t.build / "native-guest" / t.opts.guest / "SceneHost.app", "--client-app", root,
                    "--shim", t.build / f"native-guest/IPAShim-{t.opts.guest}.dylib"]
    return command + ["--precompile-app", "--check"]


def history():
    folder = t.out / "history"
    hints = t.opts.history
    assert list(hints.glob("*.locations"))
    shutil.copytree(hints, folder / "cache/translations/system-code")
    _, row = t.run(t.UI, folder, "install", compare=True)
    log = (folder / "install.txt").read_text(encoding="utf8")
    assert "inserted shim base=" in log and re.search(r"system=[1-9]\d*/", log) and row["blocks"]
    command = scene_check(t.out / (t.UI + ".app"), folder)
    invoke(command, 1)
    assert "App database built" in invoke(command[:-1], 0)
    invoke(command, 0)


def check():
    root = t.out / (t.UI + ".app")
    folder = t.out / "status"
    path = cache(root, folder)
    command = scene_check(root, folder)
    invoke(command, 1)
    assert not folder.exists()
    # Duplicated in one list, absent in the other. A single-step PC
    # in both lists must not enable the shim either.
    hints = path.parent / "system-code"
    hints.mkdir(parents=True)
    pc = 0x180000000
    step = pc | (1 << 57)
    (hints / "a.locations").write_bytes(struct.pack("<3Q", pc, pc, step))
    (hints / "b.locations").write_bytes(struct.pack("<Q", step))
    t.run(t.UI, folder, "install", compare=True)
    log = (folder / "install.txt").read_text(encoding="utf8")
    assert "system=0/0" in log and "inserted shim base=" not in log
    invoke(command, 1) # translated, without a database of its own
    assert "App database built" in invoke(command[:-1], 0)
    marker = path.with_suffix(".bin.installed")
    receipt = marker.read_bytes()
    complete = path.read_bytes()
    lock = path.with_suffix(".bin.lock")
    with lock.open("xb") as f:
        f.write(b"held")
        f.flush()
        invoke(command, 0)
        busy = invoke(command[:-1], 4)
        assert "candidates=" not in busy and "[translations] loaded" not in busy
        assert marker.read_bytes() == receipt and path.read_bytes() == complete
    assert lock.read_bytes() == b"held"
    lock.unlink()
    invoke(command + ["--strict-signatures"], 1)
    invoke(command[:-2] + ["--check"], 2)
    with path.open("r+b") as f:
        f.seek(8)
        identity = f.read(8)
        f.seek(8)
        f.write(bytes(8))
    invoke(command, 1)
    with path.open("r+b") as f:
        f.seek(8)
        f.write(identity)
        f.seek(0, 2)
        f.write(complete[32:55])
    invoke(command, 1)
    assert "new=0 " in invoke(command[:-1], 0)
    assert path.read_bytes() == complete
    invoke(command, 0)
    receipt = marker.read_bytes()
    marker.write_bytes(receipt[:-1])
    invoke(command, 1)
    marker.write_bytes(receipt)
    with path.open("r+b") as f:
        f.truncate(len(complete) - 1)
    invoke(command, 1)
    path.write_bytes(complete)
    with (root / t.UI).open("ab") as f:
        f.write(b"update")
    invoke(command, 1)


def store():
    """The App's own LaunchServices database: built after the translations, again for an update, never by halves."""
    root = t.out / (SURVEY + ".app")
    folder = t.out / "store"
    command = scene_check(root, folder)
    base = folder / "cache/installed" / t.bundle_id(root)
    ready, fresh, log = (base.with_name(base.name + suffix) for suffix in (".store", ".new", ".log"))
    invoke(command, 1)
    assert "App database built" in invoke(command[:-1], 0)
    invoke(command, 0)
    names = sorted(p.name for p in ready.iterdir())
    assert "Client.id" in names and "LaunchServices.csstore" in names and not fresh.exists(), names
    shutil.rmtree(ready)
    invoke(command, 1)
    with subprocess.Popen(command[:-1], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                          creationflags=subprocess.CREATE_NO_WINDOW) as parent:
        deadline = time.monotonic() + 60
        while not fresh.exists() and time.monotonic() < deadline:
            time.sleep(.01)
        assert fresh.exists() and parent.poll() is None
        parent.kill()
    for _ in range(50): # the log is held open by the child alone
        try:
            log.unlink()
            break
        except PermissionError:
            time.sleep(.1)
    assert not log.exists() and not ready.exists(), "the build outlived the process that waited for it"
    invoke(command, 1)
    assert "App database built" in invoke(command[:-1], 0) and not fresh.exists()
    invoke(command, 0)
    ids = (ready / "Client.id").read_bytes()
    root.rename(root.with_name("Renamed.app"))
    command = scene_check(root.with_name("Renamed.app"), folder)
    invoke(command, 1)
    assert "App database built" in invoke(command[:-1], 0)
    assert (ready / "Client.id").read_bytes() != ids


def cancel():
    root = t.out / (t.WIDE + ".app")
    folder = t.out / "kill"
    path = cache(root, folder)
    command = args(root, folder) + ["--precompile-app"]
    # Use an old identity with a valid completion marker. After a kill
    # there must be a .previous, a usable prefix and no completion marker.
    t.run(t.WIDE, folder, "install")
    invoke(command + ["--check"], 0)
    old = bytearray(path.read_bytes())
    old[8] ^= 1
    path.write_bytes(old)
    invoke(command + ["--check"], 1)
    previous = path.with_suffix(".bin.previous")
    wait()
    with subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          creationflags=subprocess.CREATE_NO_WINDOW) as child:
        deadline = time.monotonic() + 90
        end = None
        while child.poll() is None and time.monotonic() < deadline:
            # A Python open of the old .bin can deny FILE_SHARE_DELETE
            # and prevent the very rename this test is trying to observe.
            if not previous.exists():
                time.sleep(.001)
                continue
            try:
                with path.open("rb") as f:
                    header = f.read(144)
                    if len(header) < 144:
                        continue
                    h = struct.unpack_from("<14Q", header, 32)
                    end = 144 + h[3] + h[5] + h[7] * 16 + h[10] * 8 + h[11] * 56 + (h[12] + h[13]) * 16
                    if f.seek(0, 2) > end + 112:
                        child.kill()
                        break
            except OSError:
                time.sleep(.001)
        else:
            child.kill()
            raise AssertionError("did not observe a second segment being written")
        print(child.communicate(timeout=30)[0].decode("utf8", "replace")[-800:])
    until = time.monotonic() + 5
    while path.with_suffix(".bin.lock").exists() and time.monotonic() < until:
        time.sleep(.005)
    assert end and path.stat().st_size > end + 112
    assert previous.read_bytes() == old and not path.with_suffix(".bin.installed").exists()
    invoke(command + ["--check"], 1)
    data = path.read_bytes()
    h2 = struct.unpack_from("<14Q", data, end)
    assert h2[0] == h[0] == 0x3130474553435049
    end2 = end + 112 + h2[3] + h2[5] + h2[7] * 16 + h2[10] * 8 + h2[11] * 56 + (h2[12] + h2[13]) * 16
    print("first complete bytes", end, "second bytes at kill", len(data) - end, "second expected", end2 - end)

    def recover(where, prefix, blocks):
        saved, row = t.run(t.WIDE, where, "recovered")
        assert row["loaded"] == blocks and row["used"] and not row["outdated"] and row["compiled"]
        assert saved.read_bytes()[:prefix] == data[:prefix] and len(t.records(saved)) > row["loaded"]

    if len(data) >= end2:
        # Windows can finish a pending WriteFile even after termination.
        # Test the untouched file first, then a torn copy in a separate cache.
        recover(folder, end2, h[11] + h2[11])
        partial = t.out / "torn"
        copy = cache(root, partial)
        copy.parent.mkdir(parents=True)
        copy.write_bytes(data[:end + 112 + h2[3] // 2])
        recover(partial, end, h[11])
    else:
        recover(folder, end, h[11])
    invoke(command + ["--check"], 1)


def make_plugin():
    """Compile the sample with the build slot held, before the test runs."""
    root = app("Late")
    fw = root / "Frameworks"
    fw.mkdir()
    tool = Path(os.environ["THEOS_HOME"])
    clang = [tool / "toolchain/windows/iphone/bin/clang.exe", "-no-canonical-prefixes", "-target",
             "arm64-apple-ios14.0", "-isysroot", tool / "theos/sdks/iPhoneOS16.5.sdk", "-fuse-ld=lld",
             "-Wl,-no_fixup_chains", "-Wl,-adhoc_codesign", "-O2"]
    main = t.out / "host.c"
    main.write_text('''#include <dlfcn.h>
#include <stdio.h>
int main(void) {
    void *h = dlopen("@executable_path/Frameworks/Z.dylib", RTLD_NOW | RTLD_LOCAL);
    if (!h) { puts(dlerror()); return 1; }
    unsigned (*run)(unsigned) = dlsym(h, "run");
    if (!run) return 2;
    Dl_info info;
    if (!dladdr(run, &info)) return 3;
    printf("late base=%p result=%u\\n", info.dli_fbase, run(0));
    return run(0) != 131328;
}
''')
    wait()
    subprocess.run(clang + [main, "-o", root / "Late"], check=True)
    source = t.out / "plugin.c"
    source.write_text('const char padding[131072] = {1};\n' +
        ''.join(f'__attribute__((noinline)) static unsigned f{i}(unsigned x) {{ return x + {i} + EXTRA; }}\n'
                for i in range(1, 513)) + 'unsigned run(unsigned x) {\n' +
        ''.join(f'x = f{i}(x);\n' for i in range(1, 513)) + 'return x; }\n')
    for name, extra in (("Z", 0), ("A", 1)):
        wait()
        subprocess.run(clang + ["-dynamiclib", "-Wl,-install_name,@rpath/" + name + ".dylib",
            f"-DEXTRA={extra}", source, "-o", fw / (name + ".dylib")], check=True)


def plugin():
    for case in ("single", "collision"):
        folder = t.out / case
        root = folder / "Late.app"
        shutil.copytree(t.opts.fixture / "Late.app", root,
                        ignore=shutil.ignore_patterns("A.dylib") if case == "single" else None)
        command = args(root, folder)
        path = cache(root, folder)
        log = invoke(command + ["--precompile-app"], 0)
        (folder / "install.txt").write_text(log)
        pred = int(re.search(r"Z.dylib base=(0x[0-9a-f]+)", log)[1], 16)
        before = t.records(path)
        invoke(command + ["--precompile-app", "--check"], 0)
        def launch(target):
            result = invoke(args(root, target) + ["--dyld-start", "--exec-timeout-ms", "60000"], 0)
            (target / "run.txt").write_text(result)
            base = int(re.search(r"late base=(0x[0-9a-fA-F]+) result=131328", result)[1], 16)
            return base, t.records(cache(root, target))
        actual, cold = launch(folder / "cold")
        loaded, _ = launch(folder)
        assert loaded == actual
        invoke(command + ["--precompile-app", "--check"], 0)
        size = (root / "Frameworks/Z.dylib").stat().st_size
        pcs = {pc: digest for pc, digest in cold.items() if actual <= pc < actual + size}
        exact = sum(before.get(pc) == digest for pc, digest in pcs.items())
        moved = sum(before.get(pc + pred - actual) == digest for pc, digest in pcs.items())
        assert len(pcs) == moved and (actual == pred) == (case == "single")
        assert (exact == moved) == (case == "single")
        stats = (folder / "run.txt").read_text()
        assert f"{moved - exact} outdated" in stats
        print(case, "predicted", hex(pred), "actual", hex(actual), "requested", len(pcs),
              "absolute", exact, "relative", moved, flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("case", choices=["large", "ui", "check", "history", "cancel", "make_plugin", "plugin", "store"])
    parser.add_argument("--runner", type=Path)
    parser.add_argument("--build", type=Path)
    parser.add_argument("--guest", default="s587", help="stage of the shim and the scene host")
    parser.add_argument("--old", type=Path)
    parser.add_argument("--fixture", type=Path)
    parser.add_argument("--history", type=Path)
    parser.add_argument("--out", type=Path, required=True)
    t.opts = parser.parse_args()
    t.build = t.opts.build
    t.out = t.opts.out.resolve()
    t.out.mkdir(parents=True)
    os.environ.update(TEMP=str(t.out), TMP=str(t.out))
    if t.opts.case in ("ui", "check", "cancel", "history", "store"):
        sample = {"cancel": t.WIDE, "store": SURVEY}.get(t.opts.case, t.UI)
        shutil.copytree(t.opts.fixture / (sample + ".app"), t.out / (sample + ".app"))
    globals()[t.opts.case]()
