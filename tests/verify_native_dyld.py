"""Route B kernel/exec regression using real cache code and raw ARM64 probes.

Builds its own NativeKernel sample without changing existing sample Apps.
The original on-disk dyld switches to the in-cache dyld itself, binds the
independent NativeDyld App, runs its constructor and main, and exits via libc.
"""
from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor
import threading
import traceback
import functools
import csv
import hashlib
import json
import os
import plistlib
import re
import struct
import shutil
import sqlite3
import subprocess
import sys
import tempfile
import contextlib
import ctypes
import time
import uuid
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from build_native_samples import THEOS, SDK, VARIANTS, clang, info_plist, run as compile_command
from build_native_dyld_sample import (build as build_dyld_sample, build_metal_air,
                                      build_signed_hello, build_system_sample, entitle, private_samples)
from verify_native import HELLO_STDOUT
from cms_agility_fixtures import build as build_agility_fixtures

RUNNER = ROOT / ".build/native/Release/ipa-runner.exe"
REPORTS = ROOT / ".build/reports"
APP = ROOT / ".build/native-tests/kernel/NativeKernel.app"

# samples/native/service_answers.m: what is asked, and the answers that a phone without an account, a passcode,
# sensors, mail or a network gives too.
SERVICE_STEPS = ("store,notification,file preview,document preview,mail,print,hotspot,wifi,vpn,widget,background task,search,"
                 "haptic,feedback,motion,passcode,face,game center,speech")
SERVICE_ANSWERS = [
    r"store products: SKErrorDomain 0 \(ASDErrorDomain 509\)", r"store pay: state 2 SKErrorDomain 0", r"store pay: removed 1",
    r"store restore: SKErrorDomain 0", r"store receipt: SKErrorDomain 0", r"store product panel: presented",
    r"store product panel closes: dismissed", r"notification permission: granted 0 no error", r"notification settings: status 1",
    r"notification pending: 1,", r"notification pending later: 1,", r"file preview: shows QLPreviewController",
    r"file preview closes: dismissed", r"document preview: shows QLPreviewController", r"document preview closes: dismissed",
    r"mail: can send 0", r"print: available 1", r"print: completed 0 no error", r"hotspot current: none",
    r"wifi name: interfaces none, info none", r"vpn load: NEVPNErrorDomain 5", r"widget reload: returned",
    r"background task: registered 1, submitted 1 no error", r"search index: no error", r"search delete: no error",
    r"haptic engine: supported 0, engine 0 com\.apple\.CoreHaptics -4809", r"feedback: returned",
    r"motion: accelerometer 0, gyro 0, magnetometer 0, device 0, frames 0", r"motion activity: 0 CMErrorDomain 103",
    r"face: success 0 com\.apple\.LocalAuthentication -5", r"passcode: success 0 com\.apple\.LocalAuthentication -5",
    r"game center: controller 0, signed in 0, GKErrorDomain 6 \(NSURLErrorDomain -1009\)", r"game center awards: 0 GKErrorDomain 6",
    r"speech: finished", r"speech with a voice: finished", r"speech samples: finished"]


def shared_commit() -> int:
    """Bytes of pagefile-backed sections that Windows has committed: SharedCommittedPages, the last field of
    SYSTEM_PERFORMANCE_INFORMATION in Windows 10."""
    data, length = (ctypes.c_uint8 * 4096)(), ctypes.c_uint32()
    ctypes.WinDLL("ntdll").NtQuerySystemInformation(2, data, len(data), ctypes.byref(length))
    return ctypes.c_uint64.from_buffer(data, 336).value * 4096


def verify_offline_loopback(execute, check, cache, shim):
    """A device without a network still has lo0: an app reaches its own server and nothing else."""
    import socket
    import threading
    import time

    options = ("--dyld-cache", cache, "--dyld-start", "--shim", shim, "--exec-timeout-ms", "40000", "--")
    app = build_system_sample("NativeOfflineLoopback", "offline_loopback.m", "-framework", "Foundation",
                              "-fobjc-arc", "-lobjc")
    try:  # a VPN of the test machine may refuse every IPv6 connection
        with socket.create_server(("::1", 0), family=socket.AF_INET6) as server:
            socket.create_connection(server.getsockname()[:2], 2).close()
        families = ()
    except OSError:
        families = ("ipv4",)
        print("NOTE this machine refuses connections to ::1: IPv4 only")
    result = execute("offline-loopback", app, *options, *families)
    check("offline-loopback-sockets-names-and-urls", result.returncode == 0 and
          result.stdout.split("\n")[1:5] == ["url a: hello", "url b: hello", "url c: error -1009", "url d: error -1009"],
          result.stdout + result.stderr[-600:])
    with socket.socket() as free:
        free.bind(("127.0.0.1", 0))
        port = free.getsockname()[1]
    seen = {}

    def reach(address, limit):
        until = time.monotonic() + limit
        while time.monotonic() < until:
            try:
                socket.create_connection((address, port), 3).close()
                return True
            except OSError:
                time.sleep(0.05)
        return False

    def look():
        seen["own"] = reach("127.0.0.1", 35)
        others = {item[4][0] for item in socket.getaddrinfo(socket.gethostname(), None, socket.AF_INET)}
        seen["others"] = [address for address in others if not address.startswith("127.") and reach(address, 0.1)]
        reach("127.0.0.1", 5)

    outside = threading.Thread(target=look)
    outside.start()
    result = execute("offline-loopback-hold", app, *options, "hold", str(port))
    outside.join()
    check("offline-server-is-reachable-from-this-computer-only", result.returncode == 0 and
          result.stdout == "held: 2 connections\n" and seen == {"own": True, "others": []},
          (seen, result.stdout + result.stderr[-600:]))


def verify_multipath(execute, check, cache, shim):
    import socket
    import threading
    from http.server import BaseHTTPRequestHandler, HTTPServer

    options = ("--dyld-cache", cache, "--dyld-start", "--shim", shim, "--network", "--trace-network",
               "--hidden-window", "--mute-audio", "--exec-timeout-ms", "20000", "--")
    raw = build_system_sample("NativeMultipathSocket", "multipath_socket.c")
    result = execute("multipath-offline", raw, "--dyld-cache", cache, "--dyld-start", "--", "offline")
    check("multipath-no-subflow-offline", result.returncode == 0 and "multipath: offline ENETUNREACH" in result.stdout,
          result.stdout + result.stderr[-600:])
    with socket.socket() as tcp, socket.socket() as refused:
        tcp.bind(("127.0.0.1", 0))
        refused.bind(("127.0.0.1", 0))  # reserve a port without listening
        tcp.listen(2)
        tcp.settimeout(20)
        received = []

        def echo():
            try:
                for _ in range(2):
                    with tcp.accept()[0] as client:
                        client.settimeout(10)
                        while data := client.recv(1024):
                            received.append(data)
                            client.sendall(data)
            except OSError as exc:
                received.append(str(exc).encode())

        thread = threading.Thread(target=echo)
        thread.start()
        result = execute("multipath-raw", raw, *options, "raw", tcp.getsockname()[1], refused.getsockname()[1])
        tcp.close()
        thread.join()
        check("multipath-single-subflow-tcp-fallback", result.returncode == 0 and b"".join(received) == b"echox" and
              "multipath: options ids fallback TCP_INFO echo half-close kevent refused" in result.stdout,
              result.stdout + result.stderr[-900:])

    session = build_system_sample("NativeMultipathSession", "multipath_session.m", "-framework", "Foundation",
                                  "-framework", "Network", "-fobjc-arc")

    class Page(BaseHTTPRequestHandler):
        def do_GET(self):
            self.send_response(200)
            self.send_header("Content-Length", "5")
            self.end_headers()
            self.wfile.write(b"hello")

        def log_message(self, *_):
            pass

    with HTTPServer(("127.0.0.1", 0), Page) as server:
        thread = threading.Thread(target=server.serve_forever)
        thread.start()
        try:
            for mode, message in (("nw", "nw handover hello=1"), ("session", "session handover status=200 hello=1 error=0")):
                result = execute("multipath-" + mode, session, *options, mode, server.server_port)
                check("multipath-" + mode + "-handover", result.returncode == 0 and message in result.stdout and
                      "[mp] connectx" in result.stderr, result.stdout + result.stderr[-900:])
        finally:
            server.shutdown()
            thread.join()


def verify_added_code(execute, check, scene_host, cache, shim, frameworks):
    """Several processes of one name at once: the next launch has what the later ones compiled, too."""
    app = build_system_sample("NativeWebProcesses", "web_processes.m", "-fobjc-arc", *frameworks, "-framework", "WebKit")
    name = "com.apple.WebKit.WebContent"
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
        left = Path(directory) / "translations/more" / name
        def launch(number):
            result = execute(f"web-processes-{number}", scene_host, "--client-app", app, "--dyld-cache", cache, "--dyld-start",
                             "--launchd-service", "com.apple.frontboard.systemappservices", "--device-state",
                             Path(directory) / f"device{number}", "--shim", shim, "--host-cache", directory, "--hidden-window",
                             "--exec-timeout-ms", "120000", "--", "dev.ipaworkbench.native.nativewebprocesses")
            compiled = [int(n) for n in re.findall(rf"\[translations\] (\d+) compiled, .*\({re.escape(name)}\)", result.stderr)]
            ok = result.returncode == 0 and "web processes verified" in result.stdout and len(compiled) == 3
            return ok, sorted(compiled), result.stderr.count(f"[translations] {name}: compiled "), "" if ok else (result.stdout + result.stderr)[-800:]
        first = launch(1)
        # Lists that are damaged, cut, empty or of no use are dropped.
        def pack(*locations):
            data = struct.pack(f"<{len(locations)}Q", *locations)
            return hashlib.sha256(data).digest() + data
        left.mkdir(parents=True, exist_ok=True)
        many = pack(*range(0x180100000, 0x180101000, 4))
        broken = {"sum": bytes(32) + many[32:], "cut": many[:-9], "empty": b"", "outside": pack(0, 4, 0x100000000, 0x180000001, 2**64 - 1)}
        for label, data in broken.items():
            (left / f"{label}.locations").write_bytes(data)
        later = launch(2), launch(3)
        kept = [label for label in broken if (left / f"{label}.locations").exists()]
        check("translations-of-processes-of-one-name-are-kept", first[0] and first[1][1] > 20000 and all(run[0] and run[2] for run in later) and
              later[1][1][-1] < first[1][1] / 4 and not kept, [first, later, kept])

def verify_image_code(execute, check, cache, *, app=None, rounds=1):
    """Use different real guest PCs on each launch, including concurrent remaps."""
    app = app or build_system_sample("NativeImageCode", "image_code.c")
    placed = re.compile(r"image code base=(0x\w+) delta=(\d+) count=8192 elapsed_ns=(\d+)")
    worker = re.compile(r"\[image-code\] base=(0x\w+) bytes=131072 hints=(\d+) prepared=(\d+) live=(\d+)")
    with tempfile.TemporaryDirectory() as directory:
        store = Path(directory) / "translations/image-code"
        def run(slot, mode, delay=250000, enabled=True):
            tag = f"image-code-{slot}-{mode}"
            result = execute(tag, app, "--dyld-cache", cache, "--dyld-start",
                             "--host-cache", directory, "--exec-timeout-ms", 15000,
                             "--", slot, mode, delay, env=dict(os.environ, IPA_PRECOMPILE_IMAGES=str(int(enabled))))
            outputs = placed.findall(result.stdout)
            jobs = worker.findall(result.stderr)
            base = outputs[0][0] if outputs else None
            ok = bool(base) and all(row[0] == base for row in outputs + jobs)
            if mode == 3:
                ok = (ok and result.returncode == 134 and f"execute fault at {base} " in result.stderr
                      and "unexpected revoked execution" not in result.stdout)
            else:
                ok = ok and result.returncode == 0 and "image code verified" in result.stdout
            ok = ok and [int(row[1]) for row in outputs] == {0:[3], 1:[3,7], 2:[7], 3:[3], 4:[3,3]}[mode]
            if not ok:
                return False, base, jobs, result.stdout + result.stderr[-1200:]
            return True, base, jobs, [int(row[2]) for row in outputs]

        cold = run(0, 4)
        files = list(store.rglob("*.offsets"))
        data = files[0].read_bytes() if len(files) == 1 else b""
        offsets = list(struct.iter_unpack("<Q", data[32:])) if len(data) % 8 == 0 else []
        pcs = {x[0] & ((1 << 56) - 1) for x in offsets}
        modes = {x[0] >> 56 for x in offsets}
        warm = run(1, 4)
        off = run(2, 0, 0, False)
        check("image-code-relocated-entry-points-and-fpcr",
              cold[0] and warm[0] and off[0] and not off[2] and len({cold[1], warm[1], off[1]}) == 3
              and len(offsets) == 16384 and len(modes) == 2 and pcs == set(range(0, 131072, 16))
              and hashlib.sha256(data[32:]).digest() == data[:32]
              and any(hints == "16384" and int(n) > 0 for _, hints, n, _ in warm[2]),
              [cold, warm, off, len(offsets), len(pcs), sorted(modes)])

        damaged = []
        if len(files) == 1 and len(data) > 32:
            # A bad checksum, an incomplete list and two correctly digested
            # lists with an impossible guest offset or a single-step bit.
            def pack(value):
                payload = struct.pack("<Q", value)
                return hashlib.sha256(payload).digest() + payload
            for slot, bad in enumerate((bytes(32) + data[32:], data[:-1], pack(131072), pack(1 << 57)), 3):
                files[0].write_bytes(bad)
                damaged.append(run(slot, 0))
        check("image-code-damaged-or-inapplicable-hints-ignored",
              len(damaged) == 4 and all(ok and jobs == [(base, "0", "0", "1")]
                                       for ok, base, jobs, _ in damaged), damaged)
        replace = run(7, 1)
        revoked = run(8, 3)
        racing = [run(9 + (i % 55), 2, (i % 7 + 1) * 500) for i in range(rounds)]
        check("image-code-execute-revoked-and-remapped-during-preparation",
              replace[0] and revoked[0] and all(x[0] for x in racing)
              and any(int(n) > 0 for _, _, n, _ in revoked[2]), [replace, revoked, racing])


EXPECTED_OUTPUT = "real-dyld: initializer\nreal-dyld: main\n"


class Group:
    """A sequence with private locals, possibly several launches on the same device."""
    console = threading.Lock()

    def __init__(self, function, params, exclusive):
        self.function = function
        self.params = params
        self.exclusive = exclusive
        self.timed = False
        self.name = function.__name__
        self.checks = []
        self.runs = []
        self.seconds = None

    def __call__(self, name, passed, detail):
        # A launch may have many assertions and a check may cover many
        # launches. Record the checkpoint, not a fictitious per-assertion cost.
        self.checks.append(dict(name=name, passed=bool(passed), detail=detail, group=self.name,
                                group_elapsed_s=time.monotonic() - self.start))
        with self.console:
            print(("PASS " if passed else "FAIL ") + name, flush=True)

    def measure(self, name, sample):
        """Record one observation. Either a functional or a timing miss fails."""
        try:
            valid, within, detail = sample()
        except Exception:
            valid, within, detail = False, False, traceback.format_exc()
        self(name, bool(valid and within), detail)
        self.checks[-1].update(valid=bool(valid), within=bool(within))

    def measure_window(self, name, log, verify, *params):
        from timing_check import TimingMiss

        def observe():
            try:
                return True, True, verify(*params, REPORTS / f"native-dyld-{log}.log")
            except TimingMiss as miss:
                return True, False, miss.args[0]
            except AssertionError as error:
                if len(error.args) == 1 and isinstance(error.args[0], dict):
                    return False, False, error.args[0]
                raise
        self.measure(name, observe)

    def skip(self, name, reason):
        self.checks.append(dict(name=name, passed=True, skipped=reason, group=self.name))
        with self.console:
            print(f"SKIP {name} ({reason})", flush=True)

    def run(self, execute):
        self.start = time.monotonic()
        try:
            with private_samples():
                self.function(self, functools.partial(execute, self), *self.params)
        except (Exception, SystemExit):
            # A missing report, compiler failure or timeout must never disappear
            # inside a Future. Keep earlier results and fail the whole suite.
            self(self.name + "-exception", False, traceback.format_exc())
        self.seconds = time.monotonic() - self.start
        if any(not row["passed"] for row in self.checks):
            (REPORTS / f"failed-{self.name}.json").write_text(
                json.dumps(dict(checks=self.checks, runs=self.runs), ensure_ascii=False, indent=2), encoding="utf8")


# WARP runs the display workload on the CPU. Only the paced-window probe
# and the layer movie need the quiet phase in their respective mixed groups.
QUIET_GROUPS = {"audio", "http_audio", "metal_timing", "web_rate", "scrolling",
                "busy_windows", "redraw", "shared_memory"}
MIXED_GROUPS = {"window_timing", "scene_services"}


def select_groups(available, only):
    if only == "quiet":
        return QUIET_GROUPS | MIXED_GROUPS
    if only == "concurrent":
        return available - QUIET_GROUPS
    if only == "audio8":
        return {"audio", "http_audio"}
    return set(only.split(","))


class Suite:
    def __init__(self):
        self.groups = []

    def parallel(self, function, *params):
        self.groups.append(Group(function, params, False))
        return function

    def timed(self, function):
        # One worker samples latency while the other workers run functional tests.
        self.parallel(function)
        self.groups[-1].timed = True
        return function

    def exclusive(self, function, *params):
        self.groups.append(Group(function, params, True))
        return function

    def run(self, jobs, execute):
        if jobs == 1:
            for group in self.groups:
                group.run(execute)
        else:
            # Only the system-wide shared commit counter needs all our workers idle.
            for group in self.groups:
                if group.exclusive:
                    group.run(execute)
            # Start the longest serial chains early. Never submit nested pools.
            long = {"photos", "color_matrix", "http_video", "scene_services", "text_input"}
            pool = ThreadPoolExecutor(max_workers=jobs)
            try:
                def measurements():
                    for group in self.groups:
                        if group.timed:
                            group.run(execute)

                pending = [pool.submit(measurements)] if any(g.timed for g in self.groups) else []
                pending.extend(pool.submit(group.run, execute)
                               for group in sorted(self.groups, key=lambda g: g.name not in long)
                               if not group.exclusive and not group.timed)
                for future in pending:
                    future.result()
            finally:
                pool.shutdown(cancel_futures=True)
        return [row for group in self.groups for row in group.checks]


def main() -> int:
    global RUNNER
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", type=Path, default=RUNNER)
    parser.add_argument("--jobs", type=int, choices=range(1, 5), default=4,
                        help="concurrent independent test groups (1 runs serially)")
    parser.add_argument("--only", help="comma-separated groups, or one WARP phase (quiet/concurrent) or audio8")
    parser.add_argument("--surface-probe", type=Path, help="pass a separately staged D3D12 probe to the basic tests")
    parser.add_argument("--vm-stage", help="use the memory probes built with -StageCacheProbe -StageName STAGE")
    parser.add_argument("--cache", type=Path, default=ROOT / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e")
    parser.add_argument("--shim", type=Path, help="test this prebuilt guest shim")
    parser.add_argument("--include-pending", action="store_true", help="also run known failing sample checks")
    parser.add_argument("--device-tree", type=Path, default=ROOT / ".build/references/device-21D61/DeviceTree.d84ap",
                        help="the device's own device tree (local data); the checks that need it are skipped without it")
    parser.add_argument("--device-tree-everywhere", action="store_true",
                        help="give the device tree to every --dyld-start run (to see what providing it by default "
                             "would break); the per-run logs are then named native-dyld-tree-*.log")
    args = parser.parse_args()
    RUNNER = args.runner.resolve()
    if args.vm_stage and not re.fullmatch(r"s[0-9]+[a-z]?", args.vm_stage):
        parser.error("invalid memory probe stage")

    def vm_probe(name):
        return RUNNER.parent / (name + (f"-{args.vm_stage}" if args.vm_stage else "") + ".exe")

    REPORTS.mkdir(parents=True, exist_ok=True)
    if not args.cache.is_file():
        parser.error("the local iOS 17 cache is required")
    if args.only in ("quiet", "concurrent", "audio8"):
        if not (args.cache.parent / "rootfs.tar").is_file():
            parser.error("the requested selection requires rootfs.tar")
        if args.only in ("quiet", "audio8"):
            if sys.platform != "win32" or not args.device_tree.is_file() or not (RUNNER.parent / "DeviceTree.d84ap").is_file():
                parser.error("audio requires Windows, --device-tree and DeviceTree.d84ap beside the runner")
            args.jobs = 1
    APP.mkdir(parents=True, exist_ok=True)
    suite = Suite()
    dyld_app = sample = None
    if args.only not in ("quiet", "audio8"):
        compile_command(clang(VARIANTS["legacy"], "-nostdlib", "-fno-stack-protector", "-Wl,-no_fixup_chains",
                              str(ROOT / "samples/native/kernel_probe.c"), "-o", str(APP / "NativeKernel")))
        info_plist(APP, "NativeKernel")
        dyld_app = build_dyld_sample()
        sample = build_signed_hello()

    # The tree describes the iPhone 15 Pro Max (D84AP, 1290x2796 at 3x): the
    # runner takes it only with the display profile of that screen.
    tree_settings = REPORTS / "display-settings-iphone-max.json"
    tree_settings.write_text(json.dumps({"profile": "iphone_max"}), encoding="utf-8")

    def execute(group, name: str, *params: str, no_device_tree: bool = False, env=None, timing=False):
        # no_device_tree: the run is about a registry without the tree.
        params = [str(param) for param in params]
        everywhere = args.device_tree_everywhere and args.device_tree.is_file()
        # The runner refuses the tree for another device or screen (the
        # default profile is the 390x844 one), so with --device-tree-everywhere
        # only the runs with the iphone_max profile get it.
        profile = "iphone13"
        if "--display-settings" in params:
            settings = json.loads(Path(params[params.index("--display-settings") + 1]).read_text(encoding="utf-8"))
            profile = settings.get("profile", "iphone13")
        everywhere = everywhere and profile == "iphone_max"
        if everywhere and not no_device_tree and "--dyld-start" in params and "--device-tree" not in params:
            at = params.index("--") if "--" in params else len(params)
            params[at:at] = ["--device-tree", str(args.device_tree)]
        if "--dyld-start" in params and "--mute-audio" not in params:
            at = params.index("--") if "--" in params else len(params)
            params.insert(at, "--mute-audio")  # nobody listens to a check; the timing stays the same
        start = time.monotonic()
        try:
            # Use the Windows foreground-work priority band only for a
            # short, explicitly clocked child. Never change the parent.
            proc = subprocess.run([str(RUNNER), *params], capture_output=True, text=True, env=env,
                                  creationflags=subprocess.ABOVE_NORMAL_PRIORITY_CLASS if timing else 0,
                                  encoding="utf-8", errors="replace", timeout=120, cwd=ROOT)
        except subprocess.TimeoutExpired as exc:
            # The run is killed; keep what it printed and let its check fail.
            def text(value):
                return value.decode("utf-8", "replace") if isinstance(value, bytes) else value or ""
            proc = subprocess.CompletedProcess(exc.cmd, -1, text(exc.stdout),
                                               text(exc.stderr) + "\n[verify] run timed out after 120 s\n")
        stem = f"native-dyld-{'tree-' if everywhere else ''}{name}"
        # Some probes deliberately restart with the same name and corrupt
        # their own code cache between runs. Keep every launch.
        attempt = 1 + sum(run["stem"] == stem for run in group.runs)
        log = stem + (f".{attempt}" if attempt > 1 else "") + ".log"
        group.runs.append(dict(stem=stem, log=log, seconds=time.monotonic() - start, code=proc.returncode))
        (REPORTS / log).write_text(proc.stdout + proc.stderr, encoding="utf-8")
        return proc

    suite.parallel(basic_tests, args)
    suite.parallel(raw_kernel, args)
    suite.parallel(simd, args)
    from verify_native_probes import host_probes, translator_oracle
    suite.parallel(translator_oracle, RUNNER)
    suite.parallel(host_probes, args.surface_probe or RUNNER.with_name("d3d12-surface-probe.exe"))
    suite.parallel(clocks, args)
    suite.parallel(files_and_sockets, args)
    suite.parallel(bootstrap, args, dyld_app, sample)
    # Real QuartzCore/CoreGraphics/ColorSync tests need the device root volume.
    if (args.cache.parent / "rootfs.tar").is_file():
        add_system_groups(suite, args, tree_settings)
    else:
        @suite.parallel
        def missing_rootfs(check, execute):
            check.skip("real-quartzcore-renders-red-layer", "no rootfs.tar")
    suite.parallel(platform, args, tree_settings)
    suite.parallel(network, args)
    suite.parallel(cpu, args)
    suite.parallel(pages, args)
    suite.parallel(translations, args)
    suite.parallel(filesystem, args)
    suite.parallel(cpu_limits, args)
    suite.parallel(containers, args)
    suite.parallel(vm, args)
    suite.parallel(threads, args)
    suite.parallel(synchronization, args)
    suite.parallel(descriptors, args)
    suite.parallel(mach, args)
    suite.parallel(ipc, args)
    suite.parallel(displays, args, tree_settings)
    suite.parallel(services, args)
    suite.parallel(validation, args, dyld_app, sample, vm_probe)
    if args.only:
        names = select_groups({group.name for group in suite.groups}, args.only)
        suite.groups = [group for group in suite.groups if group.name in names]
        missing = names - {group.name for group in suite.groups}
        if missing:
            parser.error("no such group: " + ", ".join(sorted(missing)))
    checks = suite.run(args.jobs, execute)
    timings = [dict(group=g.name, exclusive=g.exclusive, timed=g.timed, seconds=g.seconds, runs=g.runs) for g in suite.groups]
    passed = all(c["passed"] for c in checks)
    (REPORTS / ("native-dyld-tree.json" if args.device_tree_everywhere else "native-dyld.json")).write_text(json.dumps({"passed": passed, "checks": checks,
        "jobs": args.jobs, "only": args.only, "timings": timings,
        "unverified": ["in-game progress after restart", "Seatbelt profiles",
                       "launchd system daemons and cross-process service lookup", "game image initialization"]},
        indent=2, ensure_ascii=False), encoding="utf-8")
    print(f"{sum(c['passed'] for c in checks)}/{len(checks)} checks passed")
    return 0 if passed else 1


def basic_tests(check, execute, args):
    basic = [sys.executable, str(ROOT / "tests/verify_native.py"), "--runner", str(RUNNER),
             "--reports", str(REPORTS)]
    if args.surface_probe:
        basic.extend(["--surface-probe", str(args.surface_probe.resolve())])
    native = subprocess.run(basic, capture_output=True,
                            text=True, encoding="utf-8", errors="replace", timeout=180, cwd=ROOT)
    (REPORTS / "native-dyld-regression.log").write_text(native.stdout + native.stderr, encoding="utf-8")
    check("native-regression", native.returncode == 0, native.stdout.strip().splitlines()[-1:])
    surface_probe = args.surface_probe or RUNNER.with_name("d3d12-surface-probe.exe")
    try:
        snapshots = subprocess.run([str(surface_probe.resolve()), "--verify-snapshots"], cwd=ROOT,
                                   capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=60)
        check("metal-batched-overlay-drawable-reuse-and-recovery",
              snapshots.returncode == 0 and "21 frames, 344064 pixels, drawable reuse, rejected batch "
              "and RGBA/BGRA verified" in snapshots.stdout, snapshots.stdout + snapshots.stderr)
    except (OSError, subprocess.TimeoutExpired) as exc:
        check("metal-batched-overlay-drawable-reuse-and-recovery", False, str(exc))
    timing = subprocess.run([sys.executable, str(ROOT / "tests/verify_overlay_timing.py")],
                            capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=30, cwd=ROOT)
    check("overlay-timing-phase-union-and-clock-validation", timing.returncode == 0, timing.stdout + timing.stderr)
    present_trace = subprocess.run([sys.executable, str(ROOT / "tests/verify_present_trace.py")],
                                   capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=30, cwd=ROOT)
    check("present-trace-completeness-and-scope-validation", present_trace.returncode == 0,
          present_trace.stdout + present_trace.stderr)
    matrix_parameters = build_system_sample("NativeColorMatrixParameters", "color_matrix_parameters.m",
                                            "-framework", "Foundation", "-framework", "QuartzCore", "-fobjc-arc")
    matrix_result = execute("color-matrix-parameters", matrix_parameters, "--dyld-cache", args.cache,
                            "--dyld-start")
    matrices = dict((name, [float.fromhex(value) for value in values.split()])
                    for name, values in re.findall(r"^matrix (\S+) (.+)$", matrix_result.stdout, re.MULTILINE))
    identity = [float(i in (0, 6, 12, 18)) for i in range(20)]
    matrix_roundtrip = [(i - 9) / 8.0 for i in range(20)]
    check("quartzcore-color-matrix-encoding-identity-and-parameter-roundtrip",
          matrix_result.returncode == 0 and matrices.get("identity") == identity and
          matrices.get("roundtrip") == matrix_roundtrip and
          re.search(r"schema key=inputColorMatrix class=\S+ value=CAColorMatrix\n", matrix_result.stdout) and
          re.search(r"schema key=inputPremultipliedValues class=\S+ value=bool\n", matrix_result.stdout) and
          "flag set=0 get=0" in matrix_result.stdout and "flag set=1 get=1" in matrix_result.stdout and
          "PASS colorMatrix parameter encoding identity and roundtrip; pixel semantics untested" in matrix_result.stdout,
          matrix_result.stdout + matrix_result.stderr[-800:])
    evidence = subprocess.run([sys.executable, str(ROOT / "tests/verify_text_input_evidence.py")],
                              capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=30, cwd=ROOT)
    check("keyboard-input-evidence-and-failure-retention", evidence.returncode == 0, evidence.stdout + evidence.stderr)
    trace = subprocess.run([sys.executable, str(ROOT / "tests/verify_keyboard_trace.py")],
                           capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=30, cwd=ROOT)
    check("keyboard-hit-path-and-event-correlation", trace.returncode == 0, trace.stdout + trace.stderr)
    retire = subprocess.run([sys.executable, str(ROOT / "tests/verify_metal_retire.py")],
                            capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=30, cwd=ROOT)
    check("metal-timing-task-separation-and-partial-tickets", retire.returncode == 0, retire.stdout + retire.stderr)


def raw_kernel(check, execute, args):
    for symbol in ("ProbeTaggedMemory", "ProbeCurrentPersona", "ProbePlatformTsd", "ProbeDyldInfo", "ProbeMacPolicy", "ProbeSysctlNames", "ProbeFiles",
                   "ProbeMemoryProtection", "ProbeNoReserve", "ProbeAnonymousNoCache", "ProbeMounts", "ProbeTimebase", "ProbeActivityIds", "ProbeObjcAssist", "ProbeSandboxQueries",
                   "ProbeSandboxExtensions", "ProbeUnsignedStatus", "ProbeThreadControl", "ProbeProcessPolicy", "ProbeCpuPolicy", "ProbeDirectory", "ProbeUnsignedPager"):
        result = execute(symbol, APP, "--call", symbol)
        check(symbol, result.returncode == 0 and f"_{symbol} -> 0 (0x0)" in result.stdout, result.stderr[-1000:])
    # vm_unix.c returns the address from the first mapping, not an invented base.
    with args.cache.open("rb") as cache:
        header = cache.read(0x20)
        cache.seek(struct.unpack_from("<I", header, 0x10)[0])
        base = struct.unpack("<Q", cache.read(8))[0]
    result = execute("shared-region", APP, "--dyld-cache", args.cache, "--call", "ProbeSharedRegion", str(base))
    check("shared-region-base-errors-detach", result.returncode == 0 and "_ProbeSharedRegion -> 0 (0x0)" in result.stdout,
          result.stderr[-1000:])


def simd(check, execute, args):
    cores = build_system_sample("NativeCpuNumber", "cpu_number.c")
    result = execute("cpu-number", cores, "--dyld-cache", args.cache, "--dyld-start", "--exec-timeout-ms", "12000")
    check("tpidr-el0-number-of-the-core", result.returncode == 0 and "PASS the number of the core" in result.stdout,
          result.stdout + result.stderr[-500:])
    zones = build_system_sample("NativeNanoZone", "nano_zone.c")
    result = execute("nano-zone", zones, "--dyld-cache", args.cache, "--dyld-start", "--exec-timeout-ms", "20000")
    check("small-blocks-from-the-nano-allocator", result.returncode == 0 and "PASS nano allocator" in result.stdout,
          result.stdout + result.stderr[-500:])
    lanes = build_system_sample("NativeAcrossLanes", "across_lanes.c")
    result = execute("across-lanes", lanes, "--dyld-cache", args.cache, "--dyld-start", "--exec-timeout-ms", "20000")
    check("simd-across-lanes-and-text-functions", result.returncode == 0 and "PASS across lanes" in result.stdout,
          result.stdout + result.stderr[-500:])
    slow = build_system_sample("NativeSimdSlowPaths", "simd_slow_paths.c")
    for name, flags in (("simd-slow-paths", ("--fast-faults",)), ("simd-slow-paths-precise", ())):
        result = execute(name, slow, "--dyld-cache", args.cache, "--dyld-start", *flags, "--exec-timeout-ms", "20000")
        check(name, result.returncode == 0 and "PASS simd slow paths" in result.stdout, result.stdout + result.stderr[-500:])
    pairs = build_system_sample("NativeExclusivePairs", "exclusive_pairs.c")
    for name, flags in (("exclusive-pairs", ("--fast-faults",)), ("exclusive-pairs-precise", ())):
        result = execute(name, pairs, "--dyld-cache", args.cache, "--dyld-start", *flags, "--exec-timeout-ms", "40000")
        check(name, result.returncode == 0 and "PASS exclusive pairs" in result.stdout, result.stdout + result.stderr[-500:])


def clocks(check, execute, args):
    calendar = build_system_sample("NativeCalendarPage", "calendar_page.c")
    result = execute("calendar-page", calendar, "--dyld-cache", args.cache, "--dyld-start", "--exec-timeout-ms", "30000")
    check("time-of-day-from-the-shared-page", result.returncode == 0 and "PASS calendar page" in result.stdout,
          result.stdout + result.stderr[-500:])
    wait_deadline = build_system_sample("NativeWaitDeadline", "wait_deadline.c")
    result = execute("mach-wait-until", wait_deadline, "--dyld-cache", args.cache, "--dyld-start",
                     "--exec-timeout-ms", "8000", "--trace-kernel")
    check("mach-wait-until-absolute-counter-and-task-exit", result.returncode == 0 and
          "Mach wait: past, three deadlines, zero and uint64 max blocked until exit" in result.stdout and
          "[kernel] trap 90 " in result.stderr, result.stdout + result.stderr[-650:])
    abort = build_system_sample("NativeAbortSafely", "abort_safely.c")
    result = execute("thread-abort-safely", abort, "--dyld-cache", args.cache, "--dyld-start",
                     "--exec-timeout-ms", "12000")
    check("thread-abort-safely-interrupt-restart-and-token", result.returncode == 0 and
          result.stdout.count("abort mode=") == 9 and
          "safe abort: nine waits, restart, queue, token and suspension preserved" in result.stdout,
          result.stdout + result.stderr[-600:])
    time_traps = build_system_sample("NativeTimeTraps", "time_traps.c")
    result = execute("time-traps", time_traps, "--dyld-cache", args.cache, "--dyld-start")
    check("arm64-fast-time-traps-clocks-registers-flags-and-four-threads", result.returncode == 0 and
          "time traps: 64-bit clocks, brackets, monotonic handoffs, registers, NZCV, dirty w16 and four threads verified" in result.stdout,
          result.stdout + result.stderr[-1500:])
    result = execute("time-traps-trace", time_traps, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel")
    check("arm64-fast-time-traps-traced-signed-w16", result.returncode == 0 and
          "[kernel] trap 3 " in result.stderr and "[kernel] trap 4 " in result.stderr and
          "sys 429496729" not in result.stderr, result.stdout + result.stderr[-1500:])
    result = execute("time-traps-selectors", time_traps, "--dyld-cache", args.cache, "--dyld-start",
                     "--trace-kernel", "--", "selectors")
    check("arm64-dirty-w16-bsd-errors-and-platform", result.returncode == 0 and
          "signed w16: BSD results/errors and ARM platform with all upper halves verified" in result.stdout,
          result.stdout + result.stderr[-1500:])
    result = execute("time-traps-host", time_traps, "--dyld-cache", args.cache, "--dyld-start",
                     "--trace-kernel", "--", "0x12345678ffffffe3")
    check("arm64-dirty-w16-keeps-ordinary-mach-trap", result.returncode == 0 and
          "dirty w16 host trap verified" in result.stdout and "[kernel] trap 29 " in result.stderr,
          result.stdout + result.stderr[-1500:])
    for label, selector, code in (("reserved", "0x12345678ffffffff", 1),
                                   ("outside", "0x80000000ffffff80", 128)):
        result = execute("time-traps-" + label, time_traps, "--dyld-cache", args.cache, "--dyld-start",
                         "--", selector)
        check("arm64-invalid-mach-trap-" + label + "-explicit-exception-stop", result.returncode == 134 and
              f"EXC_SYSCALL (7) code={code}: exception delivery is not implemented" in result.stderr,
              result.stdout + result.stderr[-1500:])
    svc_immediate = build_system_sample("NativeSvcImmediate", "svc_immediate.c")
    result = execute("svc-immediate", svc_immediate, "--dyld-cache", args.cache, "--dyld-start")
    check("svc-immediate-independent-bsd-errors-and-mach-port", result.returncode == 0 and
          "SVC immediates 0/0x50/0x80/0xffff: BSD result, error carry and Mach port verified" in result.stdout,
          result.stdout + result.stderr[-1000:])


def files_and_sockets(check, execute, args):
    datagrams = build_system_sample("NativeLocalDatagrams", "local_datagrams.c")
    invalid_sockets = build_system_sample("NativeSocketInvalid", "socket_invalid.c")
    result = execute("socket-invalid", invalid_sockets, "--dyld-cache", args.cache, "--dyld-start")
    check("invalid-socket-domain-errors-and-descriptor-lifetime", result.returncode == 0 and
          "invalid socket families: EAFNOSUPPORT, no descriptor leak and EMFILE precedence verified" in result.stdout,
          result.stdout + result.stderr[-1000:])
    async_file = build_system_sample("NativeFileAsync", "file_async.c")
    result = execute("file-async", async_file, "--dyld-cache", args.cache, "--dyld-start")
    check("file-async-open-ioctl-dup-and-fcntl", result.returncode == 0 and
          "file async: open flags, dup state, ioctl, fcntl, data and directory verified" in result.stdout,
          result.stdout + result.stderr[-1000:])
    pipes = build_system_sample("NativePipeFileports", "pipe_fileport.c")
    result = execute("pipe-fileports", pipes, "--dyld-cache", args.cache, "--dyld-start")
    check("pipe-fileports-aliases-and-end-of-file", result.returncode == 0 and "pipe fileports, aliases and EOF OK" in result.stdout,
          result.stdout + result.stderr[-1000:])
    from verify_sync_writes import verify as verify_sync_writes
    try:
        verify_sync_writes(RUNNER, args.cache, REPORTS)
        check("vnode-sync-dsync-writev-and-unclosed-recovery", True, "both isolated devices recovered aXcdef")
    except (OSError, RuntimeError, subprocess.TimeoutExpired) as exc:
        check("vnode-sync-dsync-writev-and-unclosed-recovery", False, str(exc))
    from verify_msync_range import verify as verify_msync_range
    try:
        verify_msync_range(RUNNER, args.cache, REPORTS)
        check("msync-range-alias-holes-and-recovery", True, "six modes including interrupted and normal shutdown")
    except (OSError, RuntimeError, subprocess.SubprocessError) as exc:
        check("msync-range-alias-holes-and-recovery", False, str(exc))
    from verify_rename_order import verify as verify_rename_order
    try:
        wrong = verify_rename_order(RUNNER, args.cache, REPORTS)
        check("rename-link-unlink-saved-before-later-contents", not wrong, wrong or "five ways to write, each stopped before a close")
    except (OSError, RuntimeError, subprocess.SubprocessError) as exc:
        check("rename-link-unlink-saved-before-later-contents", False, str(exc))
    result = execute("local-datagrams", datagrams, "--dyld-cache", args.cache, "--dyld-start", "--exec-timeout-ms", "12000")
    check("local-datagram-socketpair-records-and-readiness", result.returncode == 0 and
          "bidirectional wake verified" in result.stdout, result.stdout + result.stderr[-1000:])
    result = execute("unknown-proc", APP, "--call", "ProbeUnknownProcInfo")
    check("unknown-interface-stops", result.returncode == 134 and "proc_info call 65535 is not implemented" in result.stderr,
          result.stderr[-1000:])
    for number, operation in [(195, "setrlimit for resource 0"), (478, "bsdthread_ctl SET_SELF with flags 32")]:
        result = execute(f"unsupported-{number}", APP, "--call", "ProbeUnsupportedUpdate", str(number))
        check(operation, result.returncode == 134 and operation + " is not implemented" in result.stderr, result.stderr[-800:])

    result = execute("strlen", "--dyld-cache", args.cache, "--cache-call", "/usr/lib/libSystem.B.dylib",
                     "strlen", "s:hello, real libsystem")
    check("cache-strlen-21", result.returncode == 0 and "_strlen -> 21 (0x15)" in result.stdout, result.stdout.strip())
    result = execute("cache-init", "--dyld-cache", args.cache, "--cache-init", "/usr/lib/libSystem.B.dylib")
    check("cache-init-no-regression", result.returncode == 134 and "libdyld.dylib+0xf234" in result.stderr,
          result.stderr[-1000:])


def bootstrap(check, execute, args, dyld_app, sample):
    framework = sample / "Frameworks/ProbeNative.framework/ProbeNative"
    inputs = [sample / "NativeHello", framework]
    originals = [hashlib.sha256(path.read_bytes()).hexdigest() for path in inputs]
    report = REPORTS / "native-dyld-entry.json"
    result = execute("entry", sample, "--dyld-cache", args.cache, "--dyld-entry-only", "--trace-kernel", "--report", report)
    data = json.loads(report.read_text(encoding="utf-8"))
    check("real-dyld-entry-and-predecessor-stop", result.returncode == 134 and
          data.get("dyld_entry") == "0x1aab7e460" and "msgh_id=3405" in result.stderr and
          "sys 336" in result.stderr and data["result"]["fault"] == "read fault at 0x0 size 4" and
          "dyld+0x6f70" in data["result"]["pc"], data)

    probe_hash = hashlib.sha256((dyld_app / "NativeDyld").read_bytes()).hexdigest()
    report = REPORTS / "native-dyld-bootstrap.json"
    result = execute("bootstrap", dyld_app, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel", "--report", report)
    data = json.loads(report.read_text(encoding="utf-8"))
    check("disk-dyld-switches-to-cache-and-runs-system-initializers",
          data.get("dyld_entry") == "0x30003d460" and data.get("cache_dyld_entry") == "0x1aab7e460" and
          "[/usr/lib/dyld (disk)+" in result.stderr and "msgh_id=3405" in result.stderr and
          "sys 73 (300000000" in result.stderr and "libobjc.A.dylib+0x2afb8" in result.stderr and
          "msgh_id=8000" in result.stderr and "libsystem_sandbox.dylib+0x24ac" in result.stderr, data)
    check("real-app-constructor-main-and-exit", result.returncode == 7 and data["result"]["exit_code"] == 7
          and data["result"]["fault"] is None and result.stdout == EXPECTED_OUTPUT
          and data["result"]["stdout"] == EXPECTED_OUTPUT and "sys 1 (7 " in result.stderr, data)
    check("integration-app-unchanged", hashlib.sha256((dyld_app / "NativeDyld").read_bytes()).hexdigest() == probe_hash, probe_hash)
    result = execute("vm-remap", dyld_app, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel", "--", "vm-remap")
    check("legacy-remap-offset-private-copy-and-per-entry-protections", result.returncode == 0 and
          "vm_remap: cross-page offset, private writes and protections verified" in result.stdout and
          "msgh_id=4813" in result.stderr, result.stdout + result.stderr[-650:])
    image_pages = build_system_sample("NativeRemapImage", "remap_image.c")
    for mode in ("untouched", "touched"):
        result = execute("remap-image-" + mode, image_pages, "--dyld-cache", args.cache, "--dyld-start", "--", mode)
        check("private-remap-image-data-" + mode, result.returncode == 0 and
              result.stdout == f"remap image {mode} 16384 bytes protected 5/5, neighbors writable\n",
              result.stdout + result.stderr[-650:])
    result = execute("vm-remap-shared", dyld_app, "--dyld-cache", args.cache, "--dyld-start", "--", "vm-remap-shared")
    check("shared-remap-offset-protections-and-source-reuse", result.returncode == 0 and
          "shared remap: offset, protections, re-alias and source address reuse verified" in result.stdout,
          result.stdout + result.stderr[-650:])
    binary = dyld_app / "NativeDyld"
    result = execute("main-image", dyld_app, "--dyld-cache", args.cache, "--dyld-start", "--", "main-image")
    check("dyld-main-image-header-and-slide", result.returncode == 0 and " verified" in result.stdout,
          result.stdout + result.stderr[-500:])
    result = execute("standalone", binary, "--exec-path", "/usr/libexec/NativeDyld", "--dyld-cache", args.cache,
                     "--dyld-start", "--exec-env", "XPC_SERVICE_NAME=dev.ipaworkbench.exec",
                     "--exec-env", "PROBE_VALUE=two words", "--", "inspect-exec")
    check("standalone-exec-path-argv-and-environment", result.returncode == 0 and
          result.stdout == "real-dyld: initializer\nreal-dyld: verified standalone path, argv and envp\n" and
          hashlib.sha256(binary.read_bytes()).hexdigest() == probe_hash, result.stdout + result.stderr[-500:])
    procargs = build_system_sample("NativeProcessArgs", "process_args.c")
    result = execute("process-args", procargs, "--dyld-cache", args.cache, "--dyld-start",
                     "--exec-env", "PROCARGS_TEST=two words", "--", "before", "")
    check("process-args2-live-stack-and-truncation", result.returncode == 0 and
          "short buffer verified" in result.stdout, result.stdout + result.stderr[-1000:])
    socketinfo = build_system_sample("NativeProcFdSocketinfoErrors", "proc_fd_socketinfo_errors.c")
    result = execute("proc-fd-socketinfo-errors", socketinfo, "--dyld-cache", args.cache, "--dyld-start")
    check("proc-pidfd-socketinfo-size-and-error-order", result.returncode == 0 and
          "proc fd socketinfo errors: short1=1 short791=1 flavor=1 pid=1 fd=1 type=1" in result.stdout,
          result.stdout + result.stderr[-1200:])
    socket_state = build_system_sample("NativeProcFdSocketinfoState", "proc_fd_socketinfo_state.c")
    result = execute("proc-fd-socketinfo-state", socket_state, "--dyld-cache", args.cache, "--dyld-start")
    check("proc-pidfd-socketinfo-dup-flags-timeouts-and-reuse", result.returncode == 0 and
          "socketinfo descriptor state and reuse verified" in result.stdout,
          result.stdout + result.stderr[-700:])
    transaction = build_system_sample("NativeTransactionExit", "transaction_exit.c")
    result = execute("transaction-exit", transaction, "--dyld-cache", args.cache, "--dyld-start",
                     "--exec-env", "XPC_FLAGS=19")
    check("libxpc-clean-exit-on-last-transaction", result.returncode == 0 and
          result.stdout == "exit deferred to last transaction\n", result.stdout + result.stderr[-650:])
    pending = build_system_sample("NativePendingEvent", "pending_event.c")
    result = execute("pending-event", pending, "--dyld-cache", args.cache, "--dyld-start")
    check("launchd-pending-event-lifetime", result.returncode == 0 and
          "register, copy, replace and remove verified" in result.stdout, result.stdout + result.stderr[-650:])
    published = build_system_sample("NativePublished", "published_event.c", "-fblocks")
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
        result = execute("notifyd-published-events", published, "--dyld-cache", args.cache, "--dyld-start",
                         "--device-state", Path(directory) / "device", "--trace-kernel",
                         "--exec-timeout-ms", "12000", "--", "fire")
    tokens = [int(v) for v in re.findall(
        r"event com\.apple\.notifyd\.matching/dev\.ipaworkbench\.subscription (?:set|removed): error=0 token=(\d+)",
        result.stderr)]
    snapshots = [int(v) for v in re.findall(
        r"event publisher com\.apple\.notifyd\.matching for com\.apple\.notifyd: (\d+) subscriptions", result.stderr)]
    check("launchd-notifyd-replacement-token-scope-and-event-delivery", result.returncode == 0 and
          "named subscription delivery and removal verified" in result.stdout and
          "nonpublisher denied name and endpoint for both tokens" in result.stdout and
          "stopped:" not in result.stderr and len(tokens) == 7 and tokens[0] and tokens[3] and
          tokens[0] != tokens[3] and tokens == [tokens[0]] * 3 + [tokens[3]] * 3 + [0] and
          len(snapshots) == 4 and snapshots == [snapshots[0], snapshots[0]+1, snapshots[0]+1, snapshots[0]],
          [tokens, snapshots, result.stdout[-300:], result.stderr[-650:]])
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
        restart_path = Path(directory) / "restart.json"
        result = execute("notifyd-publisher-restart", published, "--dyld-cache", args.cache, "--dyld-start",
                         "--device-state", Path(directory) / "device", "--trace-kernel",
                         "--report", restart_path,
                         "--exec-timeout-ms", "24000", "--", "restart")
        restart_shutdown = json.loads(restart_path.read_bytes()).get("service_shutdown", {}) if restart_path.exists() else {}
    snapshots = [int(v) for v in re.findall(
        r"event publisher com\.apple\.notifyd\.matching for com\.apple\.notifyd: (\d+) subscriptions", result.stderr)]
    publishers = re.findall(r"connection lookup com\.apple\.notifyd\.matching -> ok \(error=0\) pid=(\d+)", result.stderr)
    check("launchd-subscription-survives-notifyd-restart", result.returncode == 0 and
          "publisher restart registration=0\nsubscription delivered after publisher restart" in result.stdout and
          "named subscription delivery and removal verified" in result.stdout and
          "starting LaunchDaemon com.apple.notifyd again" in result.stderr and "stopped:" not in result.stderr and
          len(publishers) == 3 and publishers[0] != publishers[1] == publishers[2] and
          len(snapshots) == 5 and snapshots == [snapshots[0]] + [snapshots[0]+1]*3 + [snapshots[0]],
          [publishers, snapshots, result.stdout[-300:], result.stderr[-650:]])
    restarted = [job for job in restart_shutdown.get("jobs", []) if job["label"] == "com.apple.notifyd"]
    check("shutdown-report-preserves-publisher-restart-and-stop-signal",
          len(restarted) == 2 and [str(job["pid"]) for job in restarted] == publishers[:2] and
          restarted[0]["shutdown_signal"] == 0 and restarted[0]["exit_code"] == 137 and
          restarted[0]["signal_to_finish_us"] is None and restarted[1]["shutdown_signal"] in (9, 15) and
          isinstance(restarted[1]["signal_to_finish_us"], int) and
          0 <= restarted[1]["signal_to_finish_us"] <= restart_shutdown["elapsed_us"] and
          all(not (job["deadline_kill"] or job["unscheduled"] or job["fault"]) for job in restarted),
          restart_shutdown)
    shutdown_app = build_system_sample("NativeShutdownLookup", "shutdown_lookup.c")
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
        stop_path = Path(directory) / "shutdown.json"
        result = execute("shutdown-lookup", shutdown_app, "--dyld-cache", args.cache, "--dyld-start",
                         "--device-state", Path(directory) / "device", "--trace-kernel",
                         "--exec-timeout-ms", "12000", "--report", stop_path, "--", "1200")
        stopped = json.loads(stop_path.read_bytes()).get("service_shutdown", {}) if stop_path.exists() else {}
    jobs = stopped.get("jobs", [])
    check("shutdown-withdraws-both-map-ports-and-trust-service",
          result.returncode == 0 and "shutdown lookup completed" in result.stdout and
          "stopped:" not in result.stderr and "did not exit" not in result.stderr and
          all(f"remove {name} of pid " in result.stderr for name in
              ("com.apple.geod", "com.apple.geod.cachedelete", "com.apple.trustd")) and
          {"com.apple.geod", "com.apple.trustd"} <= {job["label"] for job in jobs} and
          all(not (job["deadline_kill"] or job["unscheduled"] or job["fault"]) for job in jobs),
          [stopped, result.stdout[-120:], result.stderr[-400:]])
    # notifyd and cfprefsd both track transactions without pressured exit.
    # Creation can write immediately. Check the deferred update on launch
    # two, then read that update back from disk on the third launch.
    job_exit = build_system_sample("NativeJobExit", "job_exit.m", "-framework", "Foundation", "-lobjc", "-fobjc-arc")
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
        results = [execute(f"job-exit-{n}", job_exit, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel",
                           "--device-state", Path(directory) / "device") for n in range(3)]
    check("launchd-clean-kill-dirty-defaults-persist",
          "[launchd] SIGTERM com.apple.cfprefsd.xpc.daemon pid=" in results[1].stderr and
          all(r.returncode == 0 and f"previous launches: {n}" in r.stdout and
              "[launchd] SIGKILL com.apple.notifyd pid=" in r.stderr and
              "did not exit" not in r.stderr and "stopped:" not in r.stderr for n, r in enumerate(results)),
          [(r.stdout[-200:], r.stderr[-700:]) for r in results])
    # launchd keeps a LaunchDaemon's endpoints while it is not running and
    # starts it again on the next request, the first time at once (a phone has
    # started it long before the App), later after ThrottleInterval.
    # Kill cfprefsd, then read a domain only a new one can answer.
    relaunch = build_system_sample("NativeDaemonRelaunch", "daemon_relaunch.m", "-framework", "Foundation", "-lobjc",
                                   "-fobjc-arc")
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
        result = execute("daemon-relaunch", relaunch, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel",
                         "--device-state", Path(directory) / "device")
    check("launchd-relaunch-killed-daemon-on-demand", result.returncode == 0 and
          "fresh domain after relaunch: empty then 9" in result.stdout and
          "[launchd] starting LaunchDaemon com.apple.cfprefsd.xpc.daemon again" in result.stderr and
          "stopped:" not in result.stderr, result.stdout + result.stderr[-900:])
    for mode in ("bootstrap", "attribute", "instance", "signal", "throttle", "concurrent"):
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            result = execute("daemon-" + mode, relaunch, "--dyld-cache", args.cache, "--dyld-start",
                             "--device-state", Path(directory) / "device", "--exec-timeout-ms", "42000", "--", mode)
        starts = re.findall(r"starting LaunchDaemon com\.apple\.mediaparserd again \((\d+) s", result.stderr)
        check("launchd-daemon-" + mode, result.returncode == 0 and f"daemon {mode} verified" in result.stdout and
              "stopped:" not in result.stderr and (mode != "throttle" or (len(starts) == 2 and int(starts[1]) >= 10)),
              (starts, result.stdout, result.stderr[-900:]))
        if mode == "concurrent":
            check("launchd-one-job-for-two-lookups", result.stderr.count("/cfprefsd mh=") == 1, result.stderr[-900:])
    second = build_system_sample("NativeDaemonSecond", "daemon_relaunch.m", "-framework", "Foundation", "-lobjc",
                                 "-fobjc-arc", "-DSECOND_CLIENT")
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
        report = Path(directory) / "pair.json"
        result = execute("daemon-second-client", relaunch, "--client-app", second, "--dyld-cache", args.cache,
                         "--dyld-start", "--device-state", Path(directory) / "device", "--report", report,
                         "--exec-timeout-ms", "42000", "--", "first-client")
        pair = json.loads(report.read_bytes()) if report.exists() else {}
    check("launchd-keeps-job-after-first-client-exits", result.returncode == 0 and
          not pair.get("server_stopped_by_host", True) and "first client finished" in pair["server"]["stdout"] and
          "second client recovered" in pair["client"]["stdout"], result.stdout + result.stderr[-900:])
    reopen = build_system_sample("NativeServiceReopen", "service_signal.m", "-framework", "Foundation")
    result = execute("service-reopen", reopen, "--dyld-cache", args.cache, "--dyld-start",
                     "--exec-timeout-ms", "20000", "--", "reopen")
    check("launchd-reopens-dead-instance-with-fresh-port", result.returncode == 0 and
          "service UUID reopened" in result.stdout, result.stdout + result.stderr[-900:])
    hardware = build_system_sample("NativeHardwareCompat", "hardware_compat.c")
    result = execute("hardware-compat", hardware, "--dyld-cache", args.cache, "--dyld-start")
    check("fixed-hardware-oids-and-errors", result.returncode == 0 and
          "integer widths and errors verified" in result.stdout, result.stdout + result.stderr[-1000:])
    pager = ROOT / ".build/native-tests/signed/NativePager"
    compile_command(clang(VARIANTS["chained"], "-Wl,-adhoc_codesign", str(ROOT / "samples/native/pager.c"),
                          "-o", str(pager)))
    pager_hash = hashlib.sha256(pager.read_bytes()).digest()
    result = execute("pager", pager, "--exec-path", "/usr/libexec/NativePager", "--dyld-cache", args.cache,
                     "--dyld-start", "--trace-kernel")
    check("signed-pager-private-rebase-and-libsystem-bind", result.returncode == 0 and
          result.stdout == "pager suffix=apped length=5\n" and
          re.search(r"\[dyld-pager\] /usr/libexec/NativePager format=(2|6) regions=\d+ fixups=[1-9]\d*",
                    result.stderr) is not None and hashlib.sha256(pager.read_bytes()).digest() == pager_hash,
          result.stdout + result.stderr[-650:])
    report = REPORTS / "native-dyld-framework.json"
    result = execute("framework", sample, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel", "--report", report)
    data = json.loads(report.read_text(encoding="utf-8"))
    check("signed-framework-real-dyld", result.returncode == 7 and result.stdout == HELLO_STDOUT
          and data["result"]["stdout"] == HELLO_STDOUT and data["result"]["fault"] is None
          and data["result"]["exit_code"] == 7 and "ProbeNative.framework/ProbeNative: verified " in result.stderr
          and "sys 397 " in result.stderr and "sys 1 (7 " in result.stderr, data)
    check("original-app-and-framework-unchanged",
          [hashlib.sha256(path.read_bytes()).hexdigest() for path in inputs] == originals, originals)
    dual = build_signed_hello(dual_hash=True)
    result = execute("dual-framework", dual, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel")
    def directory_types(path):
        binary = path.read_bytes()
        offset = 32
        for _ in range(struct.unpack_from("<I", binary, 16)[0]):
            cmd, length = struct.unpack_from("<II", binary, offset)
            if cmd == 0x1d:
                start, size = struct.unpack_from("<II", binary, offset + 8)
                signature = binary[start:start+size]
                slots = struct.iter_unpack(">II", signature[12:12+8*struct.unpack_from(">I", signature, 8)[0]])
                return {slot: signature[at+37] for slot, at in slots if slot in (0, 0x1000)}
            offset += length
        return {}
    check("dual-CodeDirectory-app-and-framework", result.returncode == 7 and result.stdout == HELLO_STDOUT and
          all(directory_types(dual / p) == {0: 1, 0x1000: 2} for p in ("NativeHello", "Frameworks/ProbeNative.framework/ProbeNative"))
          and "ProbeNative.framework/ProbeNative: verified " in result.stderr, result.stdout)
    expected_errors = {"bad-v1": "CMS hash agility V1 CodeDirectory digest mismatch",
                       "bad-v2": "CMS hash agility V2 CodeDirectory digest mismatch",
                       "missing": "CMS has no signed hash agility attribute for alternate CodeDirectory"}
    # The CMS fixtures are generated with PowerShell 7 features (ConvertFrom-Json
    # -AsHashtable). Without pwsh the strict-CMS checks are reported as skipped,
    # never as passed. Strict CMS validation is a paused, opt-in diagnostic mode.
    if not shutil.which("pwsh"):
        check.skip("reject-CMS-agility", "PowerShell 7 (pwsh) not installed")
    else:
      with tempfile.TemporaryDirectory(dir=APP.parent) as temp:
        for name, fixture in build_agility_fixtures(Path(temp)):
            result = execute("agility-" + name, fixture, "--dyld-cache", args.cache, "--dyld-start", "--strict-signatures")
            check("reject-CMS-agility-" + name, result.returncode == 3 and expected_errors[name] in result.stderr,
                  result.stderr[-350:])


def gles_burst_result(result):
    passed = (result.returncode == 0 and "PASS gles burst" in result.stdout and result.stdout.count(": right") == 6)
    waits = re.findall(r"12 pictures in \d+ ms, longest wait (\d+) ms: (right|WRONG)", result.stdout)
    slow = (result.returncode == 1 and "FAIL gles burst" in result.stdout and len(waits) == 3 and
            "not presented" not in result.stdout and len(re.findall(r"on the screen .+: right", result.stdout)) == 3 and
            any(status == "WRONG" for _, status in waits))
    return passed or slow, passed, result.stdout + result.stderr[-600:]


def gles_screen_colors(folder, done):
    # Read every presentation in order. The writer holds each BMP exclusively
    # until complete. Release the 12 MB frames as we go, even on a long run.
    shown = []
    number = 1
    while True:
        path = folder / ("frame.bmp" if number == 1 else f"frame-{number}.bmp")
        finished = done.is_set()
        try:
            with path.open("rb") as f:
                header = f.read(54)
                if header[:2] != b"BM" or struct.unpack_from("<ii", header, 18) != (1170, -2532):
                    raise ValueError(f"unexpected screen in {path.name}")
                inside = set()
                for x, y in ((330, 630), (650, 630), (330, 950), (650, 950)):
                    f.seek(54 + (y * 1170 + x) * 4)
                    inside.add(f.read(3)[::-1].hex())
        except (FileNotFoundError, PermissionError):
            if finished:
                if path.exists():
                    raise
                return shown, number - 1
            done.wait(.02)
            continue
        color = inside.pop()
        if not inside and set(color) == {"0", "f"} and color not in shown[-1:]:
            shown.append(color)
        path.unlink()
        number += 1


def add_system_groups(suite, args, tree_settings):
    # IPAShim inserted by the real dyld (development profile: developer mode +
    # CS_GET_TASK_ALLOW -> 21D61 AMFI policy 0x15f) and attached over the bridge.
    sys.path.insert(0, str(ROOT / "src"))
    from build_guest_shim import build as build_shim
    shim = args.shim.resolve() if args.shim else build_shim()
    # Scene host (real BoardServices/FrontBoardServices/UIKitServices, the
    # system-app side) + a plain UIKit App: launch callbacks, a real
    # UIWindowScene from the host's scene and software-composited pixels.
    from build_scene_host import build as build_scene_host
    scene_host = build_scene_host(APP.parent / "SceneHost.app")
    if args.only not in ("quiet", "audio8"):
        layer = build_system_sample("NativeLayer", "display_probe.m", "-DPROBE_LAYER", "-framework", "QuartzCore",
                                    "-framework", "CoreGraphics", "-lobjc")
    uikit = ("-framework", "UIKit", "-framework", "Metal", "-framework", "QuartzCore", "-framework", "CoreGraphics",
             "-framework", "Foundation", "-lobjc", "-fobjc-arc")
    from verify_native_probes import add_probes
    add_probes(suite, args, shim, scene_host, uikit)

    @suite.parallel
    def host_calendar(check, execute):
        if sys.platform == "win32":
            from verify_host_calendar import verify as verify_calendar
            calendar = build_system_sample("NativeHostCalendar", "host_calendar.c")
            ok, detail = verify_calendar(RUNNER, calendar, args.cache, REPORTS / "native-dyld-host-calendar.log")
            check("host-calendar-send-once-delivery", ok, detail)
        result = execute("layer", layer, "--dyld-cache", args.cache, "--dyld-start")
        check("real-quartzcore-renders-red-layer", result.returncode == 0 and "center RGBA 255 0 0 255" in result.stdout,
              result.stdout + result.stderr[-400:])
        words = build_system_sample("NativeLastWords", "last_words.m", "-framework", "Foundation", "-lobjc", "-fobjc-arc")
        for end, said in (("uncaught", ("ended with signal 6", "libsystem_c.dylib: abort() called",
                                        "libc++abi.dylib: terminating due to uncaught exception")),
                          ("suspended", ("libdispatch.dylib: BUG IN CLIENT OF LIBDISPATCH: Release of a suspended object",))):
            result = execute("last-words-" + end, words, "--dyld-cache", args.cache, "--dyld-start", "--", end)
            check("last-words-of-system-libraries-" + end, result.returncode == 134 and
                  all(line in result.stderr for line in ("the system libraries said", *said)), result.stderr[-1500:])

    @suite.parallel
    def color_matrix(check, execute):
        with tempfile.TemporaryDirectory(prefix="ipa-color-matrix-") as temporary:
            matrix_validation = subprocess.run(
                [sys.executable, str(ROOT / "tests/verify_color_matrix.py"), "--runner", str(RUNNER),
                 "--shim", str(shim), "--out", str(Path(temporary) / "results")],
                capture_output=True, text=True, encoding="utf8", errors="replace", timeout=600, cwd=ROOT)
            matrix_report = Path(temporary) / "results/results.json"
            if matrix_report.exists():
                shutil.copy2(matrix_report, REPORTS / "native-dyld-color-matrix.json")
            # Keep the runner logs, and after a pixel or rejection failure the 1.9 GB of pictures too.
            saved = REPORTS / "native-dyld-color-matrix"
            if saved.exists():
                saved = REPORTS / ("native-dyld-color-matrix-" + uuid.uuid4().hex)
            shutil.copytree(Path(temporary) / "results", saved,
                            ignore=None if matrix_validation.returncode else shutil.ignore_patterns("*.bmp", "device"))
            check("quartzcore-color-matrix-descriptor-bridge-and-rgba", matrix_validation.returncode == 0,
                  matrix_validation.stdout + matrix_validation.stderr)

    @suite.parallel
    def network_services(check, execute):
        verify_multipath(execute, check, args.cache, shim)
        again = build_system_sample("NativeXpcServiceAgain", "xpc_service_again.m", "-framework", "Foundation",
                                    "-Wl,-needed_framework,Social", "-fobjc-arc")
        with tempfile.TemporaryDirectory(dir=REPORTS, ignore_cleanup_errors=True) as directory:
            result = execute("xpc-service-again", again, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim,
                             "--device-state", directory, "--exec-timeout-ms", "90000")
        check("xpc-service-that-has-ended-starts-again-for-the-next-request", result.returncode == 0 and
              "SERVICE done" in result.stdout and result.stderr.count("DataMigration.framework/XPCServices/") >= 3,
              result.stdout + result.stderr[-500:])
        clock_app = build_system_sample("NativeProcessClock", "process_clock.c")
        result = execute("process-clock", clock_app, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        check("task-cpu-clock-sleep-live-and-terminated-worker", result.returncode == 0 and
              "thread_cpu_ns=" in result.stdout and "task_after_join_us=" in result.stdout, result.stdout + result.stderr[-350:])
        # The app's decoder registry lists the host's H.264 decoder through the
        # paravirtualized driver. The session itself goes to videocodecd, which
        # is started on demand; it still needs audiomxd's AudioSession, so
        # only the absence of a stop is required of it here. VideoToolbox also
        # brings up mediaserverd, whose capture prewarm (21D61 CMImaging
        # 0x1d5c186a4 MTLCreateSystemDefaultDevice) assumes a GPU, as every
        # iPhone has: run it with the Metal driver, like an App.
        video = build_system_sample("NativeVideoDecode", "video_decode.c", "-framework", "VideoToolbox",
                                    "-framework", "CoreMedia", "-framework", "CoreVideo", "-framework", "CoreFoundation")
        result = execute("video-decode", video, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        check("videotoolbox-paravirtualized-h264-in-decoder-registry",
              "hardware decode supported: avc1=1" in result.stdout and "encoder list: status 0," in result.stdout and
              "stopped:" not in result.stderr,
              result.stdout + result.stderr[-1500:])
        # mediaplaybackd asks for the late pictures behind the first one of a
        # movie: with one IDR picture in all of it the rest has to come still.
        drains = build_system_sample("NativeVideoDrains", "video_drains.c", "-framework", "VideoToolbox",
                                     "-framework", "CoreMedia", "-framework", "CoreVideo", "-framework", "CoreFoundation")
        result = execute("video-drains", drains, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        check("videotoolbox-keeps-its-references-behind-finish-delayed-frames",
              result.returncode == 0 and "PASS video drains" in result.stdout,
              result.stdout + result.stderr[-1500:])
        # configd's network information (NetworkInformation.m): the original
        # nwi_state_copy and accessors against getifaddrs; none without a network.
        network_info = build_system_sample("NativeNetworkInformation", "network_information.c")
        result = execute("network-information", network_info, "--dyld-cache", args.cache, "--dyld-start",
                         "--shim", shim, "--network", "--exec-timeout-ms", "20000")
        check("network-information-lists-default-route-interfaces", result.returncode == 0 and
              ", failures 0" in result.stdout and "family 2: 0 " not in result.stdout,
              result.stdout + result.stderr[-600:])
        result = execute("network-information-offline", network_info, "--dyld-cache", args.cache, "--dyld-start",
                         "--shim", shim, "--exec-timeout-ms", "20000")
        check("network-information-absent-offline", result.returncode == 1 and
              result.stdout == "no network information\n", result.stdout + result.stderr[-600:])
        verify_offline_loopback(execute, check, args.cache, shim)

    @suite.timed
    def audio(check, execute):
        if sys.platform == "win32":
            def remote_io():
                audio = build_system_sample("NativeAudioOutput", "audio_output.m", "-framework", "AudioToolbox",
                                            "-framework", "AVFAudio", "-framework", "Foundation", "-fobjc-arc", "-lobjc")
                report = REPORTS / "native-dyld-audio.json"
                report.unlink(missing_ok=True)
                result = execute("audio", audio, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim,
                                 "--mute-audio", "--report", report)
                data = json.loads(report.read_text(encoding="utf-8"))["result"] if report.exists() else {}
                delivery = re.search(r"audio delivery ([\d.]+) of requested rate", result.stdout)
                valid = (result.returncode == 0 and "audio cycle 1" in result.stdout and "audio cycle 2" in result.stdout and
                         data.get("audio_muted") is True and delivery and
                         data.get("audio_submitted_frames", 0) >= data.get("audio_non_silent_frames", 0) > 0 and
                         data.get("audio_played_frames", 0) > 0)
                if delivery:
                    data["requested_rate_ratio"] = float(delivery[1])
                return valid, bool(delivery and 0.90 <= float(delivery[1]) <= 1.10), data or result.stderr[-600:]
            if args.only != "audio8":
                check.measure("remoteio-windows-audio-stop-restart", remote_io)
            # The shim's RemoteIO is a registered AudioComponent, so system
            # libraries that instantiate RemoteIO themselves reach it too.
            apis = build_system_sample("NativeAudioApis", "audio_apis.m", "-framework", "AVFoundation",
                                       "-framework", "AudioToolbox", "-framework", "OpenAL", "-framework", "CoreMedia",
                                       "-framework", "Foundation", "-fobjc-arc", "-lobjc")

            # audio_apis.m returns 1 both for API errors and for an unexpected
            # position at the sampling instant.
            def position():
                result = execute("audio-" + mode, apis, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim,
                                 "--mute-audio", "--", mode)
                passed = result.returncode == 0 and f"{mode} verified" in result.stdout
                observed = result.returncode == 1 and re.fullmatch(pattern, result.stdout.strip())
                return passed or observed, passed, result.stdout[-300:] + result.stderr[-400:]

            for mode, name, pattern in (
                ("openal", "registered-remoteio-openal-augraph", r"OpenAL state 0x1012 offset [1-9]\d* error 0"),
                ("engine", "registered-remoteio-avaudioengine", r"AVAudioEngine running 1 output rate [1-9]\d* position [\d.]+"),
                ("queue", "audiomxd-audioqueue", r"AudioQueue callbacks [1-9]\d* sample time [1-9]\d* \(status 0\)"),
                ("player", "audiomxd-avaudioplayer", r"AVAudioPlayer prepared 1 play 1 playing 1 duration 2.00 position [\d.]+"),
            ):
                if args.only != "audio8" or mode in ("queue", "player"):
                    check.measure(f"{name}-playback-advances", position)
            # Queues that play all they have been given end by themselves, and give every buffer back:
            # also a last one of a few frames, right behind the one before it, as a speech has it.
            ends = build_system_sample("NativeAudioQueueEnd", "audio_queue_end.m", "-framework", "AudioToolbox",
                                       "-framework", "AVFoundation", "-framework", "Foundation", "-lobjc")
            result = execute("audio-queue-end", ends, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim,
                             "--mute-audio", "--exec-timeout-ms", "60000")
            check("audio-queues-end-and-return-every-buffer", result.returncode == 0 and
                  "audio queues ended by themselves" in result.stdout, result.stdout[-1500:] + result.stderr[-400:])
            # launchd starts audiomxd again after it dies; its ResetAtClose
            # endpoints die with it, so the session reports media services
            # lost, then reset, and a new queue plays.
            result = execute("audio-queue-reset", apis, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim,
                             "--mute-audio", "--", "queue-reset")
            check("audiomxd-relaunch-media-services-reset",
                  result.returncode == 0 and "queue-reset verified" in result.stdout and
                  "media services lost 1 reset 1" in result.stdout,
                  result.stdout[-400:] + result.stderr[-600:])
            # With the device's tree the kernel has the speaker amplifier's
            # IOAudio2Device, VirtualAudio routes to it and the HAL writes
            # the mix into its ring: the queue's 440 Hz tone must be what
            # reaches the host output. The HAL's first cycle runs code for
            # the first time and comes late, after which it places the next
            # one anew: one break at most. The ramps at both ends add a few
            # crossings to the tone's.
            if args.device_tree.is_file():
                def device():
                    report = REPORTS / f"native-dyld-{label}.json"
                    report.unlink(missing_ok=True)
                    with tempfile.TemporaryDirectory(prefix="ipa-speaker-") as directory:
                        result = execute(label, apis, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim,
                                         "--mute-audio", "--device-tree", args.device_tree, "--display-settings", tree_settings,
                                         "--device-state", directory, "--report", report, "--", mode)
                    devices = json.loads(report.read_text(encoding="utf-8")).get("audio_devices", []) if report.exists() else []
                    speaker = next((d for d in devices if d.get("uid") == "Speaker"), {})
                    frames = speaker.get("non_silent_frames", 0)
                    valid = (result.returncode == 0 and f"{mode} verified" in result.stdout and frames > 0 and
                             10000 <= speaker.get("peak_millionths", 0) <= 1000000 and
                             speaker.get("host_submitted_frames", 0) > 0 and "host_dropped_frames" in speaker)
                    within = speaker.get("host_dropped_frames") == 0
                    detail = {"devices": devices, "tail": result.stdout[-200:] + result.stderr[-400:]}
                    if mode == "queue":
                        tone = speaker.get("rising_crossings", 0) * 48000 / frames if frames else 0
                        detail["tone_hz"] = round(tone, 1)
                        valid &= (430 <= tone <= 465 and "[audio-first] audible_qpc_us=" in result.stderr and
                                  "discontinuities" in speaker)
                        within &= frames > 24000 and speaker.get("discontinuities", 9) <= 1
                    else:
                        within &= frames > 12000
                    return valid, within, detail

                for mode, label, name in (
                    ("queue", "audio-speaker", "speaker-ioaudio2-device-receives-the-queue-tone"),
                    ("avplayer", "audio-avplayer-tree", "avplayer-with-device-tree-plays-through-the-speaker-device"),
                ):
                    check.measure(name, device)
            else:
                check.skip("speaker-ioaudio2-device-receives-the-queue-tone", "no device tree")
                check.skip("avplayer-with-device-tree-plays-through-the-speaker-device", "no device tree")
            if args.only == "audio8":
                return
            # AVPlayer plays a file of the App's own container in mediaplaybackd,
            # which reads it there and hands it to mediaparserd as a fileport.
            with tempfile.TemporaryDirectory(prefix="ipa-avplayer-") as directory:
                result = execute("audio-avplayer", apis, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim,
                                 "--mute-audio", "--device-state", directory, "--", "avplayer")
            check("mediaplaybackd-avplayer-local-file-playback-advances",
                  result.returncode == 0 and "avplayer verified" in result.stdout,
                  result.stdout[-300:] + result.stderr[-400:])

    @suite.parallel
    def vendor(check, execute):
        vendor_app =build_system_sample("NativeVendorIdentifier", "vendor_identifier.m", "-framework", "UIKit",
                                         "-framework", "Foundation", "-fobjc-arc")
        with tempfile.TemporaryDirectory(dir=APP.parent) as directory:
            base = Path(directory)
            ids = []
            for index, (bundle, device) in enumerate((("org.probe.vendor.alpha", "first"),
                    ("org.probe.vendor.beta", "first"), ("org.probe.other.alpha", "first"),
                    ("org.probe.vendor.alpha", "second"), ("org.probe.vendor.alpha", "first"))):
                fixture = base / f"launch-{index}.app"
                shutil.copytree(vendor_app, fixture)
                manifest = fixture / "Info.plist"
                info = plistlib.loads(manifest.read_bytes())
                info["CFBundleIdentifier"] = bundle
                manifest.write_bytes(plistlib.dumps(info))
                result = execute(f"vendor-{index}", fixture, "--dyld-cache", args.cache, "--dyld-start",
                                 "--shim", shim, "--device-state", base / device)
                try:
                    identifier = uuid.UUID(result.stdout.strip()) if result.returncode == 0 else None
                except ValueError:
                    identifier = None
                ids.append(identifier)
            check("vendor-uuid-relaunch-vendor-and-device-isolation", all(i and i.version == 4 for i in ids) and
                  ids[0] == ids[1] == ids[4] and len(set(ids)) == 3, [str(i) for i in ids])
        persistence = subprocess.run([sys.executable, str(ROOT / "tests/verify_persistent_save.py"),
                                      "--runner", str(RUNNER), "--cache", str(args.cache)], cwd=ROOT,
                                     capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=510)
        (REPORTS / "native-dyld-persistent-save.log").write_text(persistence.stdout + persistence.stderr, encoding="utf-8")
        check("application-volume-restart-and-device-isolation", persistence.returncode == 0 and
              "Five guest launches verified" in persistence.stdout, persistence.stdout[-500:] + persistence.stderr[-500:])

    @suite.parallel
    def surfaces(check, execute):
        pools = build_system_sample("NativeSurfacePool", "surface_pool.m", "-fobjc-arc", "-framework", "Foundation",
                                    "-framework", "IOSurface")
        result = execute("surface-pool", pools, "--dyld-cache", args.cache, "--dyld-start")
        check("iosurface-memory-pools-and-surviving-surface", result.returncode == 0 and
              "pool create, ensure, flush and surviving surface OK" in result.stdout, result.stdout + result.stderr[-1000:])
        limits = build_system_sample("NativeIOSurfaceLimits", "iosurface_limits.c", "-framework", "IOSurface",
                                     "-framework", "CoreFoundation")
        result = execute("iosurface-limits", limits, "--dyld-cache", args.cache, "--dyld-start")
        check("iosurface-dimensions-and-footprint-alignment", result.returncode == 0 and
              "IOSurface maximum 16384x16384, pitch 256, placement 512" in result.stdout,
              result.stdout + result.stderr[-500:])
        result = execute("iosurface-pixels", limits, "--dyld-cache", args.cache, "--dyld-start", "--", "pixels")
        check("iosurface-create-pixel-storage-lock-release", result.returncode == 0 and
              "IOSurface 37x19 pixel rows retained across unlock/lock" in result.stdout,
              result.stdout + result.stderr[-500:])
        check("iosurface-dictionary-attachments-readback-and-replacement", result.returncode == 0 and
              "IOSurface nested and empty dictionary attachments round-tripped" in result.stdout,
              result.stdout + result.stderr[-500:])
        check("iosurface-bulk-attachments-masked-fields", result.returncode == 0 and
              "16 bulk fields preserved" in result.stdout, result.stdout + result.stderr[-500:])
        check("iosurface-ownership-ledger-and-access", result.returncode == 0 and
              "IOSurface ownership moved 16384 bytes" in result.stdout, result.stdout + result.stderr[-500:])
        check("iosurface-remove-one-and-all", result.returncode == 0 and
              "IOSurface removed individual and all keys" in result.stdout, result.stdout + result.stderr[-500:])
        result = execute("iosurface-client-address", limits, "--dyld-cache", args.cache, "--dyld-start", "--", "client")
        check("iosurface-client-address-pages", result.returncode == 0 and
              "IOSurface over client memory shares its pages" in result.stdout, result.stdout + result.stderr[-500:])
        surface_cache = build_system_sample("NativeSurfaceCacheMode", "surface_cache_mode.m",
                                           "-framework", "IOSurface", "-framework", "CoreFoundation")
        with tempfile.TemporaryDirectory(prefix="ipa-surface-cache-") as directory:
            result = execute("iosurface-cache-mode", surface_cache, "--dyld-cache", args.cache,
                             "--dyld-start", "--device-state", directory)
        check("iosurface-write-combine-pixels-seeds-mode-and-invalid-rejection", result.returncode == 0 and
              "surface cache mode: 0x400 and default pixels, seeds, mode readback and invalid-mode rejection verified"
              in result.stdout, result.stdout + result.stderr[-800:])
        surface_planes = build_system_sample("NativeSurfacePlaneLayout", "surface_plane_layout.c",
                                            "-framework", "IOSurface", "-framework", "CoreFoundation")
        with tempfile.TemporaryDirectory(prefix="ipa-surface-planes-") as directory:
            result = execute("iosurface-plane-layout", surface_planes, "--dyld-cache", args.cache,
                             "--dyld-start", "--device-state", directory)
        check("iosurface-plane-bases-and-component-arrays", result.returncode == 0 and
              "surface plane layout: verified" in result.stdout, result.stdout + result.stderr[-800:])
        surface_identity = build_system_sample("NativeSurfaceOwnershipIdentity", "surface_ownership_identity.c",
                                              "-framework", "IOSurface", "-framework", "CoreFoundation")
        with tempfile.TemporaryDirectory(prefix="ipa-surface-identity-") as directory:
            result = execute("iosurface-ownership-identity", surface_identity, "--dyld-cache", args.cache,
                             "--dyld-start", "--device-state", directory)
        check("iosurface-identity-ownership-ledgers-permissions-and-token-refs", result.returncode == 0 and
              "surface ownership identity: self token, tag transfer, preserve-tag and invalid identities verified"
              in result.stdout and "surface ownership identity: policy error order preserves ledgers and token references"
              in result.stdout, result.stdout + result.stderr[-800:])
        ownership_server = build_system_sample("NativeSurfaceOwnershipServer", "surface_ownership_pair.c",
                                              "-framework", "IOSurface", "-framework", "CoreFoundation")
        ownership_client = build_system_sample("NativeSurfaceOwnershipClient", "surface_ownership_pair.c",
                                              "-framework", "IOSurface", "-framework", "CoreFoundation")
        ownership_report = REPORTS / "native-surface-ownership-pair.json"
        with tempfile.TemporaryDirectory(prefix="ipa-surface-ownership-pair-") as directory:
            result = execute("iosurface-ownership-pair", ownership_server, "--client-app", ownership_client,
                             "--dyld-cache", args.cache, "--dyld-start", "--device-state", directory,
                             "--report", ownership_report, "--", "serve")
        ownership_pair = json.loads(ownership_report.read_text(encoding="utf-8"))
        check("iosurface-live-and-exited-foreign-identity-rejection", result.returncode == 0 and
              not ownership_pair["server_stopped_by_host"] and
              all(ownership_pair[role]["exit_code"] == 0 and not ownership_pair[role]["fault"]
                  for role in ("server", "client")) and
              "surface ownership pair: live and exited foreign identities preserve self ledgers and token references"
              in ownership_pair["client"]["stdout"], ownership_pair)
        surface_port = build_system_sample("NativeSurfacePort", "surface_port.c",
                                           "-framework", "IOSurface", "-framework", "CoreFoundation")
        with tempfile.TemporaryDirectory(prefix="ipa-surface-port-") as directory:
            result = execute("iosurface-port", surface_port, "--dyld-cache", args.cache,
                             "--dyld-start", "--device-state", directory)
        check("iosurface-port-identities-rights-options-and-object-lifetime", result.returncode == 0 and
              "surface port: identity, COPY/MOVE refs, options, pixels and export lifetimes verified; PASS exit=0"
              in result.stdout, result.stdout + result.stderr[-1000:])
        surface_server = build_system_sample("NativeSurfacePortServer", "surface_port_pair.c",
                                             "-framework", "IOSurface", "-framework", "CoreFoundation")
        surface_client = build_system_sample("NativeSurfacePortClient", "surface_port_pair.c",
                                             "-framework", "IOSurface", "-framework", "CoreFoundation")
        surface_report = REPORTS / "native-surface-port-pair.json"
        with tempfile.TemporaryDirectory(prefix="ipa-surface-port-pair-") as directory:
            result = execute("iosurface-port-pair", surface_server, "--client-app", surface_client,
                             "--dyld-cache", args.cache, "--dyld-start", "--device-state", directory,
                             "--report", surface_report, "--", "serve")
        surface_pair = json.loads(surface_report.read_text(encoding="utf-8"))
        check("iosurface-cross-task-cached-wc-pixels-and-creator-exit", result.returncode == 0 and
              not surface_pair["server_stopped_by_host"] and
              all(surface_pair[role]["exit_code"] == 0 and not surface_pair[role]["fault"]
                  for role in ("server", "client")) and
              "surface port pair: creator identity expired before independent late lookup"
              in surface_pair["client"]["stdout"] and
              "surface port pair: cached/WC COPY_SEND, MOVE_SEND, bidirectional pixels and creator-exit lifetime verified; PASS exit=0"
              in surface_pair["client"]["stdout"], surface_pair)
        text_view = build_system_sample("NativeTextPixels", "uikit_text_pixels.m", "-framework", "UIKit",
                                        "-framework", "QuartzCore", "-framework", "CoreGraphics", "-fobjc-arc")
        result = execute("text-pixels", text_view, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        check("original-uikit-chinese-label-pixels", result.returncode == 0 and
              "label hidden red 5760 white 0" in result.stdout and
              re.search(r"label visible red [1-9]\d* white [1-9]\d*", result.stdout) is not None,
              result.stdout + result.stderr[-500:])
        mps = build_system_sample("NativeMetalMPS", "metal_mps.m", "-framework", "MetalPerformanceShaders",
                                  "-framework", "Metal", "-framework", "Foundation", "-fobjc-arc")
        result = execute("metal-mps", mps, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        check("mps-image-kernel-initialization", result.returncode == 0 and
              "MPS Gaussian blur device and sigma 1.25 verified" in result.stdout, result.stdout + result.stderr[-500:])
        caps = build_system_sample("NativeMetalCaps", "metal_caps.m", "-framework", "Metal", "-framework",
                                   "Foundation", str(SDK / "System/Library/Frameworks/IOKit.framework/Versions/A/IOKit.tbd"), "-fobjc-arc")
        result = execute("metal-caps", caps, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        check("guest-apple9-metal-device-capabilities", result.returncode == 0 and
              "Apple9 sample counts 1/2/4;" in result.stdout, result.stdout + result.stderr[-500:])
        space = build_system_sample("NativeVolumeSpace", "volume_space.m", "-framework", "Foundation", "-fobjc-arc")
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as device:
            result = execute("volume-space", space, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim, "--device-state", device)
        check("volume-space-for-important-use", result.returncode == 0 and
              "the space for important use is the free space verified" in result.stdout, result.stdout + result.stderr[-500:])

    @suite.parallel
    def metal_tessellation(check, execute):
        from metal_patch_air import verify
        verify(check, execute, args.cache, shim)

    @suite.parallel
    def metal_functional(check, execute):
        metal_cases(check, execute, [
            ("Library", "metal_library.m", "name lookup, missing function and compiler NSError verified"),
            ("Arguments", "metal_arguments.m", "async options, mixed function types, result and stitching arguments verified"),
            ("Cast", "metal_cast.m", "R32Uint GPU writes visible as eight RG16Float pixel pairs and eight RGBA8 pixels, read back through both own formats"),
            ("Compute", "metal_compute.m", "compute two group shapes, 22 buffer words and 32 texture pixels verified"),
            ("TextureBlits", "metal_texture_blits.m", "padded subregion and PVRTC Morton words verified"),
            ("Pipeline", "metal_pipeline.m", "multisample depth, separate libraries and labels verified"),
            ("Draw", "metal_draw.m", "all 64 GPU pixels verified"),
            ("DrawPages", "metal_draw_pages.m", "draw pages: queues=2 rounds=12 draws=5496 pixels=16488"),
            ("VertexIds", "metal_vertex_ids.m", "vertex and instance ids with draw bases verified"),
            ("RenderWrites", "metal_render_writes.m",
             "64 fragment cells, 3 vertex words, 64 texture marks and a GPU readback pass verified"),
            ("PassSize", "metal_pass_size.m",
             "pass sizes verified: 256 cells, direct and indirect, with and without attachment"),
            ("DrawableSize", "metal_drawable_size.m",
             "drawable initialization, explicit resize, isolation and 567 GPU pixels verified"),
            ("Batch", "metal_draw_batch.m", "alternating render-target and shader-input roles verified"),
            ("Fence", "metal_fence.m", "cross-thread waiter verified\nMetal MTLFence between passes and encoder execution status verified"),
            ("Submit", "metal_submit.m", "Metal submit false false true, callback gate and 64 bytes verified"),
            ("Markers", "metal_markers.m", "64 GPU bytes across transfer lists verified\noverlapping copy inside one mip and slice verified"),
            ("Resolve", "metal_resolve.m", "two array mip resolves and untouched slice verified"),
            ("DepthResolve", "metal_depth_resolve.m", "PASS depth and stencil resolves with every filter"),
            ("Scissor", "metal_scissor.m", "PASS scissor rectangles and indices past their ends"),
            ("Viewports", "metal_viewports.m", "PASS viewports, scissors and layers: 192 RGBA pixels"),
            ("ICB", "metal_icb.m", "PASS CPU ICB compute and render: 64 RGBA pixels"),
            ("NothingBound", "metal_nothing_bound.m", "PASS draws and dispatches without their buffers"),
            ("StencilFaces", "metal_stencil_faces.m", "PASS stencil references and masks for each face"),
            ("Linkage", "metal_linkage.m", "32 pixels verified with reordered fragment inputs"),
            ("Raster", "metal_raster.m", "64 D16 depth bias pixels"),
            ("Bindings", "metal_bindings.m", "LOD override and restoration verified"),
            ("PVRTC", "metal_pvrtc.m", "1x1 mip and original compressed bytes verified"),
            ("ETC", "metal_etc.m", "150 GPU pixels, edge blocks and compressed bytes verified"),
            ("ASTC", "metal_astc.m", "49 GPU samples, edge block update, padded compressed readback, mip and slice verified"),
            ("LargeBlocks", "metal_large_blocks.m", "PASS large block pictures"),
            ("Packed", "metal_packed.m", "four packed 16-bit formats verified by GPU samples and padded readback"),
            ("R8SRGB", "metal_r8_srgb.m", "R8 sRGB padded transfers, mip samples, linear filtering and render clear verified"),
            ("Heaps", "metal_heaps.m", "alias reuse, blit bytes, release accounting passed"),
            ("SPIResources", "metal_spi_resources.m", "rounding modes and a YCbCr texture verified"),
            ("States", "metal_states.m", "one-slot queue and GPU retirement passed"),
            ("AppStates", "metal_app_states.m", "stencil view, opaque texels and 16-byte rows verified"),
            ("Invariant", "metal_invariant.m", "an invariant position is the same in two vertex functions verified"),
            ("DeviceQueries", "metal_device_queries.m", "PASS metal device queries"),
            ("NarrowIntegers", "metal_narrow_integers.m", "PASS narrow integers"),
            ("SamplePosition", "metal_sample_position.m", "PASS sample positions"),
            ("ChooseBuffer", "metal_choose_buffer.m", "PASS a run-time choice of buffers"),
            ("ParallelEncoder", "metal_parallel_encoder.m", "PASS a parallel render encoder"),
            ("Reflection", "metal_reflection.m", "PASS pipeline reflection bindings"),
        ])

    # PresentWaits measures 100 consecutive 1/60 s intervals to within 0.06 ms.
    @suite.timed
    def metal_timing(check, execute):
        metal_cases(check, execute, [
            ("PresentTime", "metal_present_time.m", "absolute deadline and drawable callbacks verified"),
        ])
        app = build_system_sample("NativeMetalPresentWaits", "metal_present_waits.m", "-framework", "Metal",
                                  "-framework", "Foundation", "-framework", "QuartzCore", "-fobjc-arc")

        def waits():
            result = execute("metal-presentwaits", app, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim, timing=True)
            # The sample distinguishes slow completion (2) and cadence (8)
            # from early reuse, ordering, missing callbacks and guest faults.
            passed = result.returncode == 0 and "timed presents hold up nothing" in result.stdout
            slow = (result.returncode == 2 and " s for the screen" in result.stdout or
                    result.returncode == 8 and " ms between pictures" in result.stdout)
            return passed or slow, passed, result.stdout + result.stderr[-500:]
        check.measure("guest-metal-presentwaits", waits)

    def metal_cases(check, execute, cases):
        for name, source, expected in cases:
            app = build_system_sample("NativeMetal" + name, source, "-framework", "Metal", "-framework",
                                      "Foundation", "-framework", "QuartzCore", "-fobjc-arc")
            result = execute("metal-" + name.lower(), app, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
            check("guest-metal-" + name.lower(), result.returncode == 0 and expected in result.stdout,
                  result.stdout + result.stderr[-500:])
            if name == "PassSize":
                for mode, reason in (("empty", "draw without target dimensions"),
                                     ("samples", "pipeline and default raster sample counts differ")):
                    rejected = execute("metal-passsize-" + mode, app, "--dyld-cache", args.cache,
                                       "--dyld-start", "--shim", shim, "--", mode)
                    check("guest-metal-passsize-reject-" + mode, rejected.returncode == 134 and
                          "IPAShim unsupported: MTLRender" in rejected.stderr and reason in rejected.stderr,
                          rejected.stdout + rejected.stderr[-650:])
                # A pass larger than its attachment draws the whole attachment.
                wide = execute("metal-passsize-wide", app, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim, "--", "wide")
                check("guest-metal-passsize-wide", wide.returncode == 0 and expected in wide.stdout, wide.stdout + wide.stderr[-650:])

    @suite.parallel
    def pixel_transfer(check, execute):
        # Planar 420f IOSurfaces (video frames): one Metal texture per plane
        # through CVMetalTextureCache, each over that plane's own storage.
        planar = build_system_sample("NativeMetalPlanar", "metal_planar_surface.m", "-framework", "Metal",
                                     "-framework", "Foundation", "-framework", "CoreVideo", "-framework", "IOSurface",
                                     "-fobjc-arc")
        result = execute("metal-planar", planar, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        check("guest-metal-planar-420f-iosurface", result.returncode == 0 and
              "420f luma and chroma planes read twice through CVMetalTextureCache" in result.stdout,
              result.stdout + result.stderr[-500:])
        # BGR10_XR IOSurfaces: shader reads, GPU writes back to the surface
        # and CPU transfers convert between XR codes and the host texels.
        xr = build_system_sample("NativeMetalXR", "metal_xr.m", "-framework", "Metal", "-framework", "Foundation",
                                 "-framework", "QuartzCore", "-framework", "IOSurface", "-fobjc-arc")
        result = execute("metal-xr", xr, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        check("guest-metal-bgr10-xr-iosurface", result.returncode == 0 and
              "BGR10_XR IOSurface words, shader reads, render clear and CPU round trip verified" in result.stdout,
              result.stdout + result.stderr[-500:])
        # The same words on the sRGB curve: QuartzCore draws HDR video into such surfaces.
        xr_srgb = build_system_sample("NativeMetalXRsRGB", "metal_xr.m", "-DXR_SRGB_PROBE", "-framework", "Metal",
                                      "-framework", "Foundation", "-framework", "QuartzCore", "-framework", "IOSurface",
                                      "-fobjc-arc")
        result = execute("metal-xr-srgb", xr_srgb, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        check("guest-metal-bgr10-xr-srgb-iosurface", result.returncode == 0 and
              "BGR10_XR IOSurface words, shader reads, render clear and CPU round trip verified" in result.stdout,
              result.stdout + result.stderr[-500:])
        xr_alpha = build_system_sample("NativeMetalXRAlpha", "metal_xr.m", "-DXR_ALPHA_PROBE",
                                       "-framework", "Metal", "-framework", "Foundation", "-framework", "CoreVideo",
                                       "-framework", "QuartzCore", "-framework", "IOSurface", "-fobjc-arc")
        result = execute("metal-xr-alpha", xr_alpha, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        check("guest-metal-b3a8-xr-alpha-two-planes", result.returncode == 0 and
              "b3a8 wide RGB and alpha shader reads, clear, pitches and padding verified" in result.stdout,
              result.stdout + result.stderr[-500:])
        transfer = build_system_sample("NativePixelTransfer", "pixel_transfer.m", "-framework", "CoreFoundation",
                                       "-framework", "CoreVideo", "-framework", "VideoToolbox", "-framework",
                                       "Foundation", "-fobjc-arc")
        result = execute("pixel-transfer", transfer, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        check("guest-pixel-transfer-420f-to-bgra", result.returncode == 0 and
              "pixel transfer 420f to BGRA 614400 pixels verified" in result.stdout,
              result.stdout + result.stderr[-500:])
        # HDR movies decode to ten bits; both transfers draw them with VideoToolbox's own shaders.
        deep = build_system_sample("NativePixelTransferHDR", "pixel_transfer_hdr.m", "-framework", "Metal", "-framework",
                                   "Foundation", "-framework", "CoreFoundation", "-framework", "CoreVideo", "-framework",
                                   "VideoToolbox", "-framework", "CoreMedia", "-framework", "IOSurface", "-fobjc-arc")
        result = execute("pixel-transfer-ten-bits", deep, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        check("guest-pixel-transfer-ten-bit-video-and-half-floats", result.returncode == 0 and
              "20 ten bit transfers, 0 wrong" in result.stdout, result.stdout[-1500:] + result.stderr[-500:])
        for variant, fourcc, pixels in [("gray", "420f", 614400), ("color", "420f", 155848),
                                         ("video", "420v", 155848), ("color-detail", "420f", 155848),
                                         ("video-detail", "420v", 155848)]:
            with tempfile.TemporaryDirectory() as work:
                result = execute("metal-pixel-transfer-" + variant, transfer, "--dyld-cache", args.cache,
                                 "--dyld-start", "--shim", shim, "--device-state", work,
                                 "--", "metal", *variant.split("-"), env=dict(os.environ, IPA_TRACE_AIR="1"))
            check("guest-metal-pixel-transfer-" + variant, result.returncode == 0 and
                  (not variant.endswith("-detail") or "pixel detail 1x1 Y and 2x2 CbCr" in result.stdout) and
                  f"pixel transfer {fourcc} to BGRA {pixels} pixels verified" in result.stdout and
                  result.stdout.count("bad pixels 0") == 2 and
                  "[air] function=VTMTSComputeFunction " in result.stderr and
                  re.search(r"\[air-result\] key=\w+ dxil=[1-9]\d* bindings=[1-9]\d* executable=1",
                            result.stderr) is not None, result.stdout + result.stderr[-500:])
        from build_native_dyld_sample import build_metal_constants
        with tempfile.TemporaryDirectory() as work:
            constants = build_metal_constants(Path(work))
            result = execute("metal-air-constants", constants, "--dyld-cache", args.cache, "--dyld-start",
                             "--shim", shim, "--device-state", Path(work) / "device")
        check("guest-metal-specialized-switch-and-computed-binding", result.returncode == 0 and
              "AIR switch i8/i64, PHIs, conversions, 32 output and 32 guard words verified" in result.stdout,
              result.stdout + result.stderr[-500:])
        air = build_metal_air()
        with tempfile.TemporaryDirectory() as device:
            result = execute("metal-air", air, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim,
                             "--device-state", device, "--", "large")
        check("guest-metal-precompiled-library", result.returncode == 0 and
              "5632 kernel words equal to the CPU, 48 threadgroup argument words, 576 pixels verified" in result.stdout and
              "four texels sampled through offsets computed in the shader" in result.stdout and
              "a kernel's writes to a texture over a private buffer are in the buffer's rows and in a second texture over them" in result.stdout and
              "the same over a shared buffer, whose bytes the CPU sees" in result.stdout and
              "a sampler without normalized coordinates samples texel centres, a normalized one the same kernel's clamped coordinates" in result.stdout and
              "argument buffer: 2 buffers, 2 textures, a sampler and a constant reached through MTLArgumentEncoder" in result.stdout and
              "resource arrays and bit fields: 12 words equal to the CPU" in result.stdout and
              "mipmap writes: level 1 by a constant, level 2 at run time, level 7 dropped, levels 0 and 3 untouched" in result.stdout and
              "kernel quad_sum and quad_max over the active threads of each quad" in result.stdout and
              "pointer phi from a computed offset: 64 words as expected" in result.stdout and
              "constexpr comparison and integer point samplers: 9 values as expected" in result.stdout and
              "run-time choice of constexpr samplers by select and phi: 12 values; return types none, struct, struct" in result.stdout and
              "render target dropped by the client stays alive until its command buffer completes" in result.stdout and
              "framebuffer fetch of a 4-sample attachment verified" in result.stdout and
              "constexpr samplers of older libraries: 21 values equal to the CPU" in result.stdout and
              "packed, inverse hyperbolic and copied values: 192 words verified" in result.stdout and
              re.search(r"SIMD-groups of \d+ lanes: 1098 words equal to the CPU", result.stdout) is not None,
              result.stdout + result.stderr[-1000:])
        with tempfile.TemporaryDirectory() as device:
            result = execute("metal-air-points", air, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim,
                             "--device-state", device, "--", "points")
        check("guest-metal-point-size-and-coordinates", result.returncode == 0 and
              "fragment coordinates and untouched pixels verified" in result.stdout, result.stdout + result.stderr[-1000:])

    @suite.parallel
    def keychain(check, execute):
        # One keychain for the device: kept between processes, separate per App, unreadable on disk.
        keychain, stranger = [build_system_sample(name, "keychain.m", "-framework", "Foundation", "-framework", "Security", "-fobjc-arc")
                              for name in ("NativeKeychain", "NativeKeychainOther")]
        with tempfile.TemporaryDirectory() as device:
            for app, mode, expected in ((keychain, "write", "errors and a stored key verified"), (stranger, "other", "no access to the item"),
                                        (keychain, "read", "the item survived the process")):
                result = execute("keychain-" + mode, app, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim,
                                 "--device-state", device, "--", mode)
                stored = b"".join(p.read_bytes() for p in Path(device).rglob("*") if p.is_file())
                check("guest-keychain-" + mode, result.returncode == 0 and expected in result.stdout and
                      b"kept secret" not in stored and b"player" not in stored, result.stdout + result.stderr[-600:])

    @suite.parallel
    def display_link(check, execute):
        link = build_system_sample("NativeDisplayLink", "display_link.m", "-framework", "Foundation",
                                   "-framework", "QuartzCore", "-fobjc-arc")
        result = execute("display-link", link, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        check("display-link-target-time-pause-and-modes", result.returncode == 0 and
              "30/15 Hz targets, pause, modes and invalidation verified" in result.stdout,
              result.stdout + result.stderr[-600:])
        result = execute("display-link-forwarding", link, "--dyld-cache", args.cache, "--dyld-start",
                         "--shim", shim, "--", "forwarding")
        check("display-link-forwards-to-actual-receiver", result.returncode == 0 and
              "fast forwarding:" in result.stdout and "invocation forwarding:" in result.stdout,
              result.stdout + result.stderr[-600:])
        lifetime = build_system_sample("NativeDisplayLinkLifetime", "display_link_lifetime.m", "-framework",
                                       "Foundation", "-framework", "QuartzCore", "-fobjc-arc")
        for mode in ("last-owner", "repeated", "reentrant", "remove-last", "target-owned"):
            with tempfile.TemporaryDirectory() as device:
                result = execute("display-link-lifetime-" + mode, lifetime, "--dyld-cache", args.cache,
                                 "--dyld-start", "--shim", shim, "--device-state", device, "--", mode)
            check("display-link-lifetime-" + mode, result.returncode == 0 and
                  "weak-clear=1 PASS" in result.stdout and
                  "all selected cases passed" in result.stdout, result.stdout + result.stderr[-600:])

    @suite.parallel
    def presentation(check, execute):
        buffers = build_system_sample("NativeMetalBuffers", "metal_buffers.m", "-framework", "Metal",
                                      "-framework", "Foundation", "-fobjc-arc")
        result = execute("metal-buffers", buffers, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        check("guest-metal-buffers-ordered-blit-and-readback", result.returncode == 0 and
              "ordered GPU copy/fill and fence readback passed" in result.stdout, result.stdout + result.stderr[-500:])
        textures = build_system_sample("NativeMetalTextures", "metal_textures.m", "-framework", "Metal",
                                       "-framework", "Foundation", "-fobjc-arc")
        result = execute("metal-textures", textures, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        check("guest-metal-texture-upload-and-subresources", result.returncode == 0 and
              "3D, BC1, 4x depth passed" in result.stdout, result.stdout + result.stderr[-500:])
        from verify_software_present import build_producer, verify_frames
        with tempfile.TemporaryDirectory() as directory:
            verify_frames(check, execute, [build_producer(), "--dyld-cache", args.cache, "--dyld-start",
                                           "--shim", shim, "--hidden-window", "--mute-audio"], Path(directory))
        from verify_frame_content import verify as verify_content
        with tempfile.TemporaryDirectory() as directory:
            verify_content(check, execute, [build_producer(), "--dyld-cache", args.cache, "--dyld-start",
                                            "--shim", shim, "--hidden-window", "--mute-audio",
                                            "--device-state", Path(directory) / "device"], Path(directory))
        quant = build_system_sample("NativeMetalClearQuantization", "metal_clear_quantization.m",
                                    "-framework", "Metal", "-framework", "Foundation", "-fobjc-arc")
        result = execute("metal-clear-quantization", quant, "--dyld-cache", args.cache, "--dyld-start",
                         "--shim", shim, "--hidden-window", "--mute-audio")
        check("metal-unorm8-clear-half-neighbors-saturation-and-fpcr", result.returncode == 0 and
              result.stdout.count("clear-edges ") == 8 and result.stdout.count("clear-green-half ") == 8 and
              result.stdout.count("clear-red-half ") == 8 and result.stdout.count("upload-exact-128 ") == 16,
              result.stdout + result.stderr[-700:])
        order = build_system_sample("NativeMetalPresentOrder", "metal_present_order.m", "-framework", "Metal",
                                    "-framework", "QuartzCore", "-framework", "Foundation", "-fobjc-arc")
        with tempfile.TemporaryDirectory() as directory:
            capture = Path(directory) / "order.bmp"
            result = execute("metal-present-order", order, "--dyld-cache", args.cache, "--dyld-start",
                             "--shim", shim, "--capture-frame", capture, "--capture-frame-count", "6",
                             "--exec-timeout-ms", "20000")
            frames = [capture] + [capture.with_name(f"order-{n}.bmp") for n in range(2, 7)]
            expected = ["0000ffff", "00ff00ff", "ff0000ff"] * 2  # BGRA
            matches = [path.is_file() and path.read_bytes()[54:] == bytes.fromhex(color)*256
                       for path, color in zip(frames, expected)]
            check("guest-metal-drawable-selectors-order-layer-ids-and-pixels",
                  result.returncode == 0 and "three guest drawable selectors and scheduled order verified" in result.stdout
                  and "two layers zero-based IDs, skipped drawable and scheduled presentation verified" in result.stdout
                  and all(matches), [matches, result.stdout, result.stderr[-600:]])
        metal = build_system_sample("NativeMetalClear", "metal_clear.m", "-framework", "Metal", "-framework",
                                    "QuartzCore", "-framework", "Foundation", "-fobjc-arc")
        metal_args = [metal, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim]
        result = execute("metal-clear", *metal_args)
        check("guest-metal-clear-readback-two-formats", result.returncode == 0 and
              "RGBA readback 255/85/0/255 15 pixels, 12 padding bytes intact" in result.stdout and
              "BGRA readback 0/85/255/255 15 pixels, 12 padding bytes intact" in result.stdout,
              result.stdout + result.stderr[-700:])
        with tempfile.TemporaryDirectory() as directory:
            capture = Path(directory) / "first.bmp"
            report = REPORTS / "native-metal-present.json"
            timings = Path(directory) / "present.csv"
            result = execute("metal-present", *metal_args, "--capture-frame", capture, "--frame-timings", timings,
                             "--report", report, "--", "present")
            bitmap = capture.read_bytes() if capture.exists() else b""
            last = capture.with_name("first-2.bmp")
            last_bitmap = last.read_bytes() if last.exists() else b""
            rows = list(csv.DictReader(timings.read_text(encoding="ascii").splitlines())) if timings.exists() else []
            # The last presented frame is read back from the swap chain at exit.
            check("last-presented-frame-written-at-exit", result.returncode == 0 and
                  last_bitmap[54:] == bytes.fromhex("ffff00ff") * 91, (len(last_bitmap), result.stderr[-500:]))
            check("dxgi-frame-times-include-uncaptured-presents", result.returncode == 0 and
                  [(r["frame"],r["source"],r["captured"]) for r in rows] ==
                  [("1","CAMetalLayer","1"),("2","CAMetalLayer","0")] and
                  int(rows[1]["dxgi_present_us"]) > int(rows[0]["dxgi_present_us"]), rows)
            present = json.loads(report.read_text(encoding="utf-8"))["result"] if result.returncode == 0 else {}
            check("cametallayer-two-presents-first-swap-chain-readback", result.returncode == 0 and
                  present.get("presented_frames") == 2 and bitmap[:2] == b"BM" and len(bitmap) == 54 + 13*7*4 and
                  struct.unpack_from("<ii", bitmap, 18) == (13, -7) and bitmap[54:] == bytes([255, 0, 255, 255]) * 91,
                  result.stdout + result.stderr[-700:])
        with tempfile.TemporaryDirectory() as directory:
            capture = Path(directory) / "spaced.bmp"
            timings = Path(directory) / "spaced.csv"
            result = execute("metal-spaced", *metal_args, "--capture-frame", capture, "--capture-frame-start", "2",
                             "--capture-frame-step", "3", "--capture-frame-count", "2", "--frame-timings", timings,
                             "--", "stride")
            rows = list(csv.DictReader(timings.read_text().splitlines())) if timings.exists() else []
            colors = {p.name: p.read_bytes()[54:] for p in capture.parent.glob("*.bmp")}
            check("spaced-dxgi-captures-with-host-submission-times", result.returncode == 0 and len(rows) == 6 and
                  [r["frame"] for r in rows if r["captured"] == "1"] == ["2","5"] and
                  all(int(r["schedule_us"])+int(r["complete_us"]) > 0 for r in rows) and
                  colors == {"spaced-2.bmp":bytes.fromhex("ffff00ff")*91,
                             "spaced-5.bmp":bytes.fromhex("ff00ffff")*91,
                             "spaced-6.bmp":bytes.fromhex("ffff00ff")*91}, rows)
        result = execute("layer-shim", layer, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim, "--trace-kernel")
        abi = re.search(r"kBridgeAbiVersion = (\d+)", (ROOT / "native/src/bridge.h").read_text(encoding="utf8"))[1]
        check("dyld-inserts-ipashim-and-bridge-attaches", result.returncode == 0 and
              "center RGBA 255 0 0 255" in result.stdout and "[amfi] dyld policy=0x15f" in result.stderr and
              f"[bridge] shim attached: guest abi {abi}, host abi {abi}\n" in result.stderr, result.stderr[-500:])

    @suite.parallel
    def host_commit(check, execute):
        # What a process takes from the commit limit of Windows before its program does anything: an App runs in about ten.
        # The records of the translator are charged as they fill up, and the areas of host functions are only mapped for a
        # process without the system's libraries. Both together were 316 MiB more.
        if sys.platform == "win32":
            class Counters(ctypes.Structure):
                _fields_ = [("size", ctypes.c_uint32), ("faults", ctypes.c_uint32)] + [(f"value{i}", ctypes.c_size_t) for i in range(8)]
            small = subprocess.Popen([str(part) for part in (RUNNER, layer, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim, "--hidden-window", "--mute-audio")],
                                     stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, creationflags=subprocess.CREATE_NO_WINDOW)
            printed, counters = small.stdout.read(), Counters()
            small.wait()
            counters.size = ctypes.sizeof(counters)
            query = ctypes.WinDLL("kernel32").K32GetProcessMemoryInfo
            query.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_uint32]
            asked = query(int(small._handle), ctypes.byref(counters), counters.size)
            check("a-small-program-commits-little", asked and small.returncode == 0 and b"center RGBA 255 0 0 255" in printed and
                  counters.value7 < 450 << 20, f"{counters.value7 >> 20} MiB")

    @suite.parallel
    def running_board(check, execute):
        rb_probe = build_system_sample("NativeRunningBoardHost", "runningboard_host.m", "-framework", "Foundation",
                                       "-lobjc", "-fobjc-arc")
        for entitled, label in ((False, "denied"), (True, "authorized")):
            with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
                root = Path(directory)
                app = rb_probe
                if entitled:
                    app = Path(shutil.copytree(rb_probe, root / rb_probe.name))
                    entitlement = root / "process-state.plist"
                    entitlement.write_bytes(plistlib.dumps({"com.apple.runningboard.process-state": True}))
                    compile_command([str(THEOS / "bin/ldid.exe"), "-Cadhoc", "-S" + str(entitlement),
                                     str(app / rb_probe.stem)])
                result = execute("runningboard-host-" + label, scene_host, "--client-app", app, "--dyld-cache", args.cache,
                                 "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                                 "--device-state", root / "device", "--shim", shim, "--hidden-window", "--mute-audio",
                                 *(["--diag-env", "RBS_QUERY_ENTITLED=1"] if entitled else []),
                                 "--exec-timeout-ms", "15000", "--", "dev.ipaworkbench.native.nativerunningboardhost")
                check("runningboard-host-process-" + label, result.returncode == 0 and
                      result.stdout.count("handle=0 domain=none code=0") == 3 and
                      "hostProcessForInstance:error: is not implemented" not in result.stderr,
                      (result.stdout[-550:], result.stderr[-400:]))
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            root = Path(directory)
            app = build_system_sample("NativeObserveExit", "service_signal.m", "-DOBSERVE_SERVICE_EXIT",
                                      "-framework", "Foundation", output_dir=root)
            entitlement = root / "process-state.plist"
            entitlement.write_bytes(plistlib.dumps({"com.apple.runningboard.process-state": True}))
            compile_command([str(THEOS / "bin/ldid.exe"), "-Cadhoc", "-S" + str(entitlement), str(app / app.stem)])
            result = execute("runningboard-exit", scene_host, "--client-app", app, "--dyld-cache", args.cache,
                             "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                             "--device-state", root / "device", "--shim", shim, "--hidden-window", "--mute-audio",
                             "--exec-timeout-ms", "25000", "--", "dev.ipaworkbench.native.nativeobserveexit")
            target = re.search(r"proc exit pid=(\d+) .* status=9", result.stdout)
            check("runningboard-signal-status-and-two-exit-handlers", result.returncode == 0 and target is not None
                  and f"[service-signal] pid={target[1]} signal=9" in result.stderr
                  and sorted(re.findall(r"exit handler (\d+) signal=1 code=9 error=0", result.stdout)) == ["0", "1"]
                  and "sibling survival, dead-name refs and ESRCH verified" in result.stdout,
                  (result.stdout[-550:], result.stderr[-400:]))

    @suite.parallel
    def device_layout(check, execute):
        device_profile = subprocess.run([sys.executable, str(ROOT / "tests/verify_device_profile.py"),
                                         "--runner", str(RUNNER), "--cache", str(args.cache), "--shim", str(shim),
                                         "--scene-host", str(scene_host)],
                                        cwd=ROOT, capture_output=True, encoding="utf-8", errors="replace", timeout=300)
        check("device-identity-and-uikit-scene-layout", device_profile.returncode == 0,
              (device_profile.stdout + device_profile.stderr)[-1200:])

    @suite.parallel
    def pointer(check, execute):
        from verify_window_pointer import verify as verify_pointer
        from verify_press_frames import verify as verify_press
        press_app = build_system_sample("NativePressFrames", "mouse_touch.m", "-DPRESS_FRAMES", "-DCONTINUOUS_DRAG",
                                        "-framework", "UIKit", "-framework", "Foundation", "-lobjc", "-fobjc-arc")
        for count in (0, 2):
            try:
                detail = verify_press(RUNNER, scene_host, press_app, args.cache, shim, REPORTS, count=count)
                passed = True
            except (RuntimeError, ValueError, KeyError, OSError, subprocess.TimeoutExpired) as exc:
                passed, detail = False, str(exc)
            check(f"first-press-extra-captures-{count}", passed, detail)
        mouse = build_system_sample("NativeMouseTouch", "mouse_touch.m", "-framework", "UIKit",
                                    "-framework", "Foundation", "-lobjc", "-fobjc-arc")
        for orientation in ("portrait", "landscape", "landscape-left"):
            suffix = "" if orientation == "portrait" else "-" + orientation
            try:
                passed, detail = verify_pointer(RUNNER, scene_host, mouse, args.cache, shim,
                                                REPORTS / f"native-dyld-mouse{suffix}.log", orientation=orientation)
            except (RuntimeError, OSError, subprocess.TimeoutExpired) as exc:
                passed, detail = False, str(exc)
            check("hidden-win32-mouse-to-uikit-view-and-pixels" + suffix, passed, detail)
        busy = build_system_sample("NativeMouseBusy", "mouse_touch.m", "-DBUSY_TOUCH", "-framework",
                                   "UIKit", "-framework", "Foundation", "-lobjc", "-fobjc-arc")
        for orientation in ("portrait", "landscape", "landscape-left"):
            try:
                passed, detail = verify_pointer(RUNNER, scene_host, busy, args.cache, shim,
                                                REPORTS / f"native-dyld-busy-{orientation}.log",
                                                orientation=orientation, busy_touch=True)
            except (RuntimeError, OSError, subprocess.TimeoutExpired) as exc:
                passed, detail = False, str(exc)
            check("busy-main-hid-cancel-new-contact-and-up-" + orientation, passed, detail)

    @suite.parallel
    def map_and_scene(check, execute):
        # Stop a live map at the host deadline. The real job must opt into
        # tracking via its launchd environment, then finish its own SIGTERM.
        map_view = build_system_sample("NativeMapProbe", "map_view.m", *uikit, "-framework", "MapKit",
                                       "-framework", "CoreLocation")
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            map_report = Path(directory) / "run.json"
            result = execute("map-shutdown", scene_host, "--client-app", map_view, "--dyld-cache", args.cache,
                             "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                             "--device-state", Path(directory) / "device", "--shim", shim, "--hidden-window",
                             "--mute-audio", "--trace-kernel", "--report", map_report, "--exec-timeout-ms", "8000", "--",
                             "dev.ipaworkbench.native.nativemapprobe")
            map_stop = json.loads(map_report.read_bytes()).get("service_shutdown", {}) if map_report.exists() else {}
        # XNU memorystatus_on_terminate picks the signal: a tracked process
        # without a transaction gets SIGKILL, a dirty one gets SIGTERM and then
        # has to finish its own clean exit.
        term = re.search(r"\[launchd\] SIGTERM com\.apple\.geod pid=(\d+) disposition=0", result.stderr)
        kill = "[launchd] SIGKILL com.apple.geod pid=" in result.stderr
        geod = [job for job in map_stop.get("jobs", []) if job["label"] == "com.apple.geod"]
        check("launchd-map-service-clean-shutdown", result.returncode == 124 and "map created" in result.stdout and
              len(geod) == 1 and geod[0]["shutdown_signal"] == (9 if term is None else 15) and
              not (geod[0]["deadline_kill"] or geod[0]["unscheduled"] or geod[0]["fault"]) and
              (kill if term is None else f"sys 336 (8 {int(term[1]):x} 1) -> x0=0" in result.stderr) and
              "[launchd] com.apple.geod exited " in result.stderr and "com.apple.geod did not exit" not in result.stderr and
              "stopped:" not in result.stderr, result.stdout[-300:] + result.stderr[-900:])
        address = build_system_sample("NativeOwnAddress", "own_address.m", *uikit)
        plist = address / "Info.plist"
        plain = plistlib.loads(plist.read_bytes()) | {"CFBundleURLTypes": [{"CFBundleURLName": "sample", "CFBundleURLSchemes": ["ipasample"]}]}
        for where, more in [("delegate", {}), ("scene", {"UIApplicationSceneManifest": {"UIApplicationSupportsMultipleScenes": False,
                                                                                      "UISceneConfigurations": {}}})]:
            plist.write_bytes(plistlib.dumps(plain | more))
            with tempfile.TemporaryDirectory() as directory:
                result = execute("own-address-" + where, scene_host, "--client-app", address, "--dyld-cache", args.cache,
                                 "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                                 "--device-state", Path(directory) / "device", "--shim", shim, "--hidden-window",
                                 "--mute-audio", "--exec-timeout-ms", "40000", "--", "dev.ipaworkbench.native.nativeownaddress")
            check("app-opens-its-own-address-in-its-" + where, result.returncode == 0 and
                  f"the App's own address came back to its {where} verified" in result.stdout, (result.stdout + result.stderr)[-800:])
        # A player that makes a CAMetalLayer for each clip kept the pictures of all of them.
        lifetime = build_system_sample("NativeMetalLayerLifetime", "metal_layer_lifetime.m", *uikit)
        with tempfile.TemporaryDirectory() as directory:
            result = execute("metal-layer-lifetime", scene_host, "--client-app", lifetime, "--dyld-cache", args.cache,
                             "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                             "--device-state", Path(directory) / "device", "--shim", shim, "--hidden-window",
                             "--mute-audio", "--exec-timeout-ms", "40000", "--", "dev.ipaworkbench.native.nativemetallayerlifetime")
        check("metal-layer-pictures-go-away-with-the-layer", result.returncode == 0 and
              "the pictures of removed layers and of old sizes are given back" in result.stdout, (result.stdout + result.stderr)[-800:])
        snapshot = build_system_sample("NativeHierarchySnapshot", "hierarchy_snapshot.m", *uikit)
        with tempfile.TemporaryDirectory() as directory:
            result = execute("hierarchy-snapshot", scene_host, "--client-app", snapshot, "--dyld-cache", args.cache,
                             "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                             "--device-state", Path(directory) / "device", "--shim", shim, "--hidden-window",
                             "--mute-audio", "--exec-timeout-ms", "20000", "--", "dev.ipaworkbench.native.nativehierarchysnapshot")
        check("view-hierarchy-snapshot-displayed-and-pending-metal-pixels", result.returncode == 0 and
              "snapshot updates=0 complete=1" in result.stdout and "snapshot updates=1 complete=1" in result.stdout,
              (result.stdout + result.stderr)[-800:])
        # WebKit's GPU process draws the page; QuartzCore there needs the
        # IOAcceleratorES service (else it waits 30 s) and the UI process
        # composites the remote layer tree's CAIOSurface contents.

    @suite.parallel
    def web(check, execute):
        web = build_system_sample("NativeWebView", "web_view.m", "-DWEB_RENDER_PROBE", *uikit,
                                  "-framework", "WebKit", "-framework", "IOSurface")
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            result = execute("web-render", scene_host, "--client-app", web, "--dyld-cache", args.cache,
                             "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                             "--device-state", Path(directory) / "device", "--shim", shim, "--hidden-window",
                             "--mute-audio", "--exec-timeout-ms", "90000", "--", "dev.ipaworkbench.native.nativewebview")
        check("wkwebview-gpu-process-page-composited", result.returncode == 0 and
              "web DOM: Open rgb(0, 64, 192)" in result.stdout and "web content rendered RGBA=0,64,192,255" in result.stdout,
              (result.stdout + result.stderr)[-1200:])
        verify_added_code(execute, check, scene_host, args.cache, shim, uikit)
        # takeSnapshotWithConfiguration: the render-server branch, done by the
        # in-process compositor; the band image checks orientation and the
        # rect's translation and scale.
        check("wkwebview-snapshot-render-server-branch", result.returncode == 0 and
              "web snapshot 1170x2532 upper RGBA=192,0,0,255 lower RGBA=0,64,192,255" in result.stdout and
              "web band snapshot 293x64 upper RGBA=192,0,0,255 lower RGBA=0,64,192,255" in result.stdout,
              (result.stdout + result.stderr)[-1200:])
        # audiomxd ends while WebKit's GPU process starts and waits for it.
        # launchd brings it back at once, as on a phone, where it has run
        # since the start: 5 s of ThrottleInterval are more than the 3 s after
        # which WebKit gives the GPU process up, and then the page never draws.
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            result = execute("web-audio-ends", scene_host, "--client-app", web, "--dyld-cache", args.cache,
                             "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                             "--device-state", Path(directory) / "device", "--shim", shim, "--hidden-window",
                             "--mute-audio", "--exec-timeout-ms", "90000", "--diag-env", "KILL_AUDIO_MS=800",
                             "--", "dev.ipaworkbench.native.nativewebview")
        check("wkwebview-page-after-the-audio-service-ended", result.returncode == 0 and
              "audio service killed: 0" in result.stdout and "web content rendered RGBA=0,64,192,255" in result.stdout and
              "[launchd] starting LaunchDaemon com.apple.audiomxd again" in result.stderr,
              (result.stdout + result.stderr)[-1200:])

    @suite.timed
    def web_rate(check, execute):
        # Canvas 2D, WebGL 1 and 2: ANGLE in WebKit's GPU process, over Metal.
        # The page reads its own pixels back; 60 empty animation frames show
        # that a page keeps the rate of the screen: 1.2 s on an RTX 4060, 3.6 s
        # while the compositor read write-combined surface memory. WARP needs
        # 4.2 s for the pixels alone, so there only a much slower page fails.
        gl = build_system_sample("NativeWebGL", "web_gl.m", *uikit, "-framework", "WebKit", "-framework", "QuartzCore")
        limit = 5600 if os.environ.get("IPA_D3D12_WARP") else 2400

        def web_frames():
            with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
                result = execute("web-gl", scene_host, "--client-app", gl, "--dyld-cache", args.cache,
                                 "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                                 "--device-state", Path(directory) / "device", "--shim", shim, "--hidden-window",
                                 "--mute-audio", "--exec-timeout-ms", "120000", "--", "dev.ipaworkbench.native.nativewebgl")
            frames = dict(re.findall(r"^(empty|webgl) 60 frames (\d+) ms", result.stdout, re.M))
            pixels = result.returncode == 0 and "web gl passed" in result.stdout and "FAIL" not in result.stdout
            check("web-canvas-webgl-1-and-2-pixels-and-page-composition", pixels, (result.stdout + result.stderr)[-1600:])
            return (pixels and len(frames) == 2, all(int(ms) < limit for ms in frames.values()),
                    {"frames_ms": frames, "limit_ms": limit, "pixels": pixels})
        check.measure("web-animation-frames-keep-the-screen-rate", web_frames)
        # Videos in a list and in a page of the App's own files. The CPU path
        # drew such a screen about five times a second; WARP draws it 13 to 22
        # times, a real GPU 60.
        clip = "/System/Library/CoreServices/BluetoothUIService.app/Banner-PID-8201-mov/Banner-PID-8201-Loop.mov"
        for name, source, frameworks, loaded, label in (
                ("NativeInlineVideo", "inline_video.m", ("AVFoundation", "CoreMedia", "QuartzCore"), "rate 1.0",
                 "inline-video-layer-keeps-the-screen-rate"),
                ("NativeWebLocalVideo", "web_local_video.m", ("WebKit", "QuartzCore"), "page: playing",
                 "local-web-page-loads-and-its-inline-video-keeps-the-screen-rate")):
            inline = build_system_sample(name, source, *uikit, *(x for f in frameworks for x in ("-framework", f)))

            def video_ticks():
                with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
                    result = execute(name.lower(), scene_host, "--client-app", inline, "--dyld-cache", args.cache,
                                     "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                                     "--device-state", Path(directory) / "device", "--shim", shim, "--hidden-window",
                                     "--mute-audio", "--exec-timeout-ms", "120000", "--diag-env", f"VIDEO_PATH={clip}",
                                     "--", "dev.ipaworkbench.native." + name.lower())
                ticks = [int(n) / int(s) for n, s in re.findall(r"(\d+) ticks in (\d) s", result.stdout)]
                valid = result.returncode == 0 and loaded in result.stdout and len(ticks) >= 2
                return valid, valid and min(ticks) >= 9, {"ticks_per_second": ticks, "tail": (result.stdout + result.stderr)[-1600:]}
            check.measure(label, video_ticks)

    @suite.parallel
    def text_input(check, execute):
        from verify_text_input import verify as verify_text
        text = build_system_sample("NativeTextInput", "text_input.m", *uikit)
        try:
            passed, detail = verify_text(RUNNER, scene_host, text, args.cache, shim, REPORTS / "native-dyld-text-input.log")
        except (RuntimeError, OSError, subprocess.TimeoutExpired) as exc:
            passed, detail = False, str(exc)
        check("window-levels-and-screen-keyboard-text-field", passed, detail)
        from verify_text_input_stress import verify as verify_text_stress
        text_stress = build_system_sample("NativeTextInputStress", "text_input.m", "-DINPUT_STRESS=12", *uikit)
        try:
            passed, detail = verify_text_stress(RUNNER, scene_host, text_stress, args.cache, shim,
                                               REPORTS / "native-dyld-text-input-stress.log")
        except (RuntimeError, OSError, subprocess.TimeoutExpired) as exc:
            passed, detail = False, str(exc)
        check("repeated-system-keyboard-and-material-rendering", passed, detail)

    @suite.parallel
    def settings_tests(check, execute):
        from verify_region_settings import build as build_region, verify as verify_region
        try:
            region = verify_region(RUNNER, scene_host, build_region(), args.cache, shim, REPORTS / "native-dyld-region-settings")
        except (RuntimeError, OSError, subprocess.TimeoutExpired) as exc:
            region = [("completed", False, str(exc))]
        for name, passed, detail in region:
            check("device-settings-" + name, passed, detail)

    @suite.parallel
    def returns(check, execute):
        # Calls and returns on the stack of the host: wrong returns, the depth that is kept, returns that skip calls.
        from verify_return_stack import verify as verify_returns
        try:
            results = verify_returns(RUNNER, REPORTS / "native-dyld-return-stack")
        except (RuntimeError, OSError, subprocess.TimeoutExpired) as exc:
            results = [("completed", False, str(exc))]
        for name, passed, detail in results:
            check("guest-returns-" + name, passed, detail)

    @suite.parallel
    def keyboard(check, execute):
        # The keys, the characters of the input method and the wheel of the PC.
        from verify_window_keyboard import build as build_keyboard, verify as verify_keyboard
        for name, log, chinese in (("window-keyboard-input-method-and-wheel", "window-keyboard", False),
                                   ("on-screen-keyboard-pinyin-to-chinese-characters", "pinyin-keyboard", True)):
            try:
                passed, detail = True, verify_keyboard(RUNNER, scene_host, build_keyboard(chinese=chinese), args.cache, shim,
                                                       REPORTS / f"native-dyld-{log}.log", chinese=chinese)
            except (AssertionError, RuntimeError, OSError, subprocess.TimeoutExpired) as exc:
                passed, detail = False, str(exc)
            check(name, passed, detail)

    @suite.timed
    def scrolling(check, execute):
        from verify_even_scrolling import build as build_even, verify as verify_even
        # Same logical mouse coordinates and refresh as the paced-window probe.
        if os.environ.get("IPA_D3D12_WARP"):
            verify_even = functools.partial(verify_even, profile="custom")
        check.measure_window("wheel-and-button-move-a-list-evenly", "even-scrolling",
                             verify_even, RUNNER, scene_host, build_even(), args.cache, shim)

    @suite.parallel
    def closing(check, execute):
        # Closing the window: the App saves in the background and is told that it ends; one that never leaves is stopped.
        from verify_window_close import build as build_leaving, verify as verify_close
        check.measure_window("window-close-lets-the-app-save-and-leave", "window-close",
                             verify_close, RUNNER, scene_host, build_leaving(), args.cache, shim)

    @suite.parallel
    def launching(check, execute):
        # The window is open before an App has drawn, with its icon, and takes no finger until then.
        from verify_launch_window import build as build_slow, verify as verify_launch
        check.measure_window("window-opens-before-the-first-frame", "launch-window",
                             verify_launch, RUNNER, scene_host, build_slow(), args.cache, shim)

    @suite.parallel
    def launch_event(check, execute):
        # notifyd asks launchd for the job behind a subscription: kbd and geod start for a notification of theirs, Siri's
        # assistantd and nfcd only once the App has asked for them (kernel.cpp starts_on_event).
        event_app = build_system_sample("NativeLaunchEvent", "launch_event.m", "-framework", "Foundation")
        result = execute("launch-event", event_app, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim, "--trace-kernel",
                         "--exec-timeout-ms", "60000", "--", "launch-event", "AppleKeyboardsPreferencesChangedNotification",
                         "com.apple.GeoServices.PreferencesSync.SettingsChanged", "AppleDatePreferencesChangedNotification",
                         "com.apple.mobile.keybagd.first_unlock", "AppleKeyboardsPreferencesChangedNotification")
        started = re.findall(r"an event of com\.apple\.notifyd\.matching starts (\S+)", result.stderr)
        check("launchd-starts-an-idle-daemon-for-its-event", result.returncode == 0 and "still answers 617" in result.stdout and
              "launch event finished" in result.stdout and started == ["com.apple.TextInput.kbd", "com.apple.geod"] and
              result.stderr.count("check-in com.apple.notifyd.matching flags=0x10 error=0 receive=1") == 2 and
              "/assistantd mh=" not in result.stderr, str(started) + result.stdout[-400:] + result.stderr[-400:])

        siri = build_system_sample("NativeAssistantEvent", "daemon_relaunch.m", "-framework", "Foundation", "-lobjc",
                                   "-fobjc-arc")
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            result = execute("assistant-event", siri, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim,
                             "--trace-kernel", "--device-state", Path(directory) / "device", "--exec-timeout-ms", "42000",
                             "--", "assistant")
        check("assistant-network-path-after-early-detect", result.returncode == 0 and
              "publisher still running after EarlyDetect" in result.stdout and "/assistantd mh=" in result.stderr and
              "event lookup com.apple.notifyd.matching" in result.stderr and "stopped:" not in result.stderr,
              result.stdout + result.stderr[-900:])

    @suite.parallel
    def services_ahead(check, execute):
        # The daemons of the system that an App asked for start with it at its next launch.
        from verify_services_ahead import build as build_asking, verify as verify_ahead
        check.measure_window("daemons-start-with-the-app-that-asked-for-them", "services-ahead",
                             verify_ahead, RUNNER, scene_host, build_asking(), args.cache, shim)

    @suite.timed
    def busy_windows(check, execute):
        # A committed animation keeps moving while the main thread is busy, at 240 Hz and with the rate unlocked.
        from verify_busy_windows import build, verify
        check.measure_window("animations-move-while-the-main-thread-is-busy", "busy-windows",
                             verify, RUNNER, scene_host, build(), args.cache, shim)

    @suite.parallel
    def scene_services(check, execute):
        # The share sheet when it is used, pages of Safari inside an App with logins that come back to it, downloads
        # that go on after the App was closed, and the paste buttons and the keyboard on an iPhone and an iPad.
        import verify_background_session
        import verify_paste_buttons
        import verify_rounded_clips
        import verify_sample_layers
        import verify_share_sheet
        import verify_web_memory
        import verify_web_pages
        for name, test in (("share-sheet-copies-performs-and-is-cancelled", verify_share_sheet),
                           ("web-pages-and-logins-inside-the-app", verify_web_pages),
                           ("background-session-downloads-uploads-and-resumes", verify_background_session),
                           ("sample-buffer-layers-show-resize-flush-and-return", verify_sample_layers),
                           ("rounded-views-that-clip-have-whole-corners", verify_rounded_clips),
                           ("ended-web-processes-give-their-memory-back", verify_web_memory),
                           ("paste-buttons-and-keyboard-upright-on-every-side", verify_paste_buttons)):
            if test is verify_sample_layers:
                if args.only == "concurrent":
                    continue
                check.measure_window(name, name, test.verify, RUNNER, scene_host, test.build(), args.cache, shim)
                continue
            if args.only == "quiet":
                continue
            try:
                passed, detail = True, test.verify(RUNNER, scene_host, test.build(), args.cache, shim,
                                                   REPORTS / f"native-dyld-{name}.log")
            except (AssertionError, RuntimeError, OSError, subprocess.TimeoutExpired) as exc:
                passed, detail = False, str(exc)
            check(name, passed, detail)

    @suite.parallel
    def scene_turn(check, execute):
        # An App turns its scene as a video player does: the window takes its shape, on an iPhone and an iPad.
        import verify_scene_turn
        for profile in ("iphone13", "ipad"):
            with tempfile.TemporaryDirectory(dir=REPORTS, ignore_cleanup_errors=True) as directory:
                try:
                    failures, _ = verify_scene_turn.verify(RUNNER, shim, scene_host, args.cache, Path(directory) / "turn", profile)
                    passed, detail = not failures, str(failures)
                except (AssertionError, RuntimeError, OSError, subprocess.TimeoutExpired) as exc:
                    passed, detail = False, str(exc)
            check("scene-turns-to-landscape-and-back-" + profile, passed, detail)

    @suite.parallel
    def pickers(check, execute):
        # The pickers of pictures and files, answered with files of the PC.
        import verify_pickers
        with tempfile.TemporaryDirectory(prefix="ipa-pickers-", ignore_cleanup_errors=True) as directory:
            for name, passed, detail in verify_pickers.verify(Path(directory), runner=RUNNER, shim=shim, cache=args.cache,
                                                              scene_host=scene_host):
                check(name, passed, detail)

    @suite.parallel
    def photos(check, execute):
        # The photo library and its folder of the PC.
        import verify_photos
        with tempfile.TemporaryDirectory(prefix="ipa-photos-", ignore_cleanup_errors=True) as directory:
            for name, passed, detail in verify_photos.verify(Path(directory), runner=RUNNER, shim=shim, cache=args.cache,
                                                             scene_host=scene_host):
                check(name, passed, detail)

    @suite.parallel
    def initializers(check, execute):
        # Unity reads a null pointer when another thread allocates while dyld still runs its initializers.
        alone = entitle(build_system_sample("NativeAloneBeforeMain", "alone_before_main.m", *uikit, "-framework", "AVFoundation",
                                            "-framework", "AVFAudio", "-framework", "AudioToolbox"),
                        "dev.ipaworkbench.native.nativealonebeforemain")
        result = execute("alone-before-main", scene_host, "--client-app", alone, "--dyld-cache", args.cache, "--dyld-start",
                         "--launchd-service", "com.apple.frontboard.systemappservices", "--shim", shim, "--hidden-window", "--mute-audio",
                         "--exec-timeout-ms", "60000", "--", "dev.ipaworkbench.native.nativealonebeforemain")
        check("app-initializers-run-without-another-thread", result.returncode == 0 and "threads before main: 1\n" in result.stdout and
              "RemoteIO version 10001, the engine's is the same" in result.stdout, result.stdout[-400:] + result.stderr[-800:])

    @suite.parallel
    def gestalt(check, execute):
        # An App that identifies the phone asks MobileGestalt much of this in a row. The large screen has the device
        # tree, the others do not.
        everything = entitle(build_system_sample("NativeGestaltAll", "gestalt_all.m", "-framework", "Foundation", "-fobjc-arc", "-lobjc",
                                                 "-lMobileGestalt"), "dev.ipaworkbench.native.nativegestaltall")
        for phone, screen in {"iphone13": "1170 2532 3 460 24", "iphone_max": "1290 2796 3 460 31", "ipad": "1668 2388 2 264 20"}.items():
            settings = REPORTS / f"native-dyld-gestalt-{phone}.json"
            settings.write_text(json.dumps({"profile": phone}), encoding="utf-8")
            result = execute("gestalt-all-" + phone, scene_host, "--client-app", everything, "--dyld-cache", args.cache, "--dyld-start",
                             "--launchd-service", "com.apple.frontboard.systemappservices", "--shim", shim, "--hidden-window",
                             "--mute-audio", "--display-settings", settings, "--exec-timeout-ms", "60000", "--",
                             "dev.ipaworkbench.native.nativegestaltall")
            answered = re.search(r"gestalt: 1091 questions, (\d+) answered", result.stdout)
            check("every-mobile-gestalt-question-answered-" + phone, result.returncode == 0 and answered and int(answered[1]) >= 500 and
                  f"main screen: {screen}\n" in result.stdout,
                  result.stdout[-300:] + result.stderr[-800:])
            # With no matching device tree the board lookup used to return
            # false. Counting answers alone cannot distinguish false from true.
            if phone == "iphone13":
                check("touch-delivery-at-120-hz-without-device-tree", result.returncode == 0 and
                      "touch delivery 120 Hz: 1" in result.stdout.splitlines(), result.stdout[-300:] + result.stderr[-800:])

    @suite.parallel
    def protected_answers(check, execute):
        app = build_system_sample("NativeGestaltProtected", "gestalt_protected.c", "-framework", "CoreFoundation",
                                  "-lMobileGestalt")

        def withheld():
            result = execute("gestalt-protected", app, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
            passed = result.returncode == 0 and "protected answers withheld without waiting" in result.stdout
            answers = re.findall(r"^question (\d): (.*?) after (\d+) ms$", result.stdout, re.M)
            # Return 3 also means an address leaked. Verify every answer up to the slow call.
            slow = (result.returncode == 3 and answers and int(answers[-1][2]) > 2000 and
                    all(int(index) == i and (answer == "f" * 40 if not i else
                        answer == "no answer" or not answer.strip("f")) for i, (index, answer, _) in enumerate(answers)))
            return passed or slow, passed, result.stdout + result.stderr[-500:]
        check.measure("system-libraries-are-refused-hardware-addresses-without-a-wait", withheld)

    @suite.parallel
    def device_services(check, execute):
        # Links, the battery and the place; every other request of the sample is answered too, most of them with "no".
        from verify_device_services import build as build_requests, verify as verify_services
        try:
            passed, detail = True, verify_services(RUNNER, scene_host, build_requests(), args.cache, shim,
                                                   REPORTS / "native-dyld-device-services.log")
        except (AssertionError, RuntimeError, OSError, AttributeError, subprocess.TimeoutExpired) as exc:
            passed, detail = False, str(exc)
        check("device-links-battery-and-place-and-every-request-answered", passed, detail)

    @suite.parallel
    def launch_services(check, execute):
        # What a file is comes from the database lsd builds from the firmware (--build-launch-services), which the
        # scene host then hands out. pasted needs it too: it asks whether the reader is the App that copied.
        types = entitle(build_system_sample("NativeFileTypes", "file_types.m", *uikit, "-framework", "UniformTypeIdentifiers",
                                            "-framework", "UserNotifications"), "dev.ipaworkbench.native.nativefiletypes")
        board = entitle(build_system_sample("NativePasteboard", "pasteboard.m", *uikit), "dev.ipaworkbench.native.nativepasteboard")
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            folder = Path(directory)
            result = execute("launch-services-build", scene_host, "--build-launch-services", "--dyld-cache", args.cache,
                             "--launch-services", folder / "database", "--shim", shim, no_device_tree=True)
            built = {p.name: p.stat().st_size for p in (folder / "database").glob("*")}
            check("launch-services-database-built-by-lsd", result.returncode == 0 and "LaunchServices database built" in result.stderr and
                  built.keys() >= {"SystemContent.csstore", "LaunchServices.csstore"} and
                  min(size for name, size in built.items() if name.endswith(".csstore")) > 1 << 20,
                  (built, result.stdout[-600:], result.stderr[-800:]))
            features = entitle(build_system_sample("NativeFeatureFlagsTable", "feature_flags_table.m", "-framework", "Foundation"),
                               "dev.ipaworkbench.native.nativefeatureflagstable")
            result = execute("feature-flags-table", scene_host, "--client-app", features, "--dyld-cache", args.cache, "--dyld-start",
                             "--launch-services", folder / "database", "--launchd-service", "com.apple.frontboard.systemappservices",
                             "--device-state", folder / "features", "--shim", shim, "--hidden-window", "--exec-timeout-ms", "60000",
                             "--", "dev.ipaworkbench.native.nativefeatureflagstable")
            check("feature-flags-table-of-init-featureflags", result.returncode == 0 and "PASS feature flags table" in result.stdout,
                  (built, result.stdout[-600:], result.stderr[-800:]))
            for name, app, name_of in (("file-types", types, "nativefiletypes"), ("pasteboard", board, "nativepasteboard")):
                result = execute(name, scene_host, "--client-app", app, "--dyld-cache", args.cache, "--dyld-start",
                                 "--launch-services", folder / "database",
                                 "--launchd-service", "com.apple.frontboard.systemappservices", "--device-state", folder / name,
                                 "--shim", shim, "--hidden-window", "--exec-timeout-ms", "60000", "--",
                                 "dev.ipaworkbench.native." + name_of)
                lines = result.stdout.splitlines()
                if name == "file-types":
                    expected = ["png is public.png, image/png", "mp4 is public.mpeg-4, video/mp4", "txt is public.plain-text, text/plain",
                                "html is public.html, text/html", "zip is public.zip-archive, application/zip",
                                "nosuch is dynamic 1, declared 0", "image/jpeg is public.jpeg, .jpeg, image 1, movie 0",
                                "a.png: public.png, package 0, application 0", "notes.rtfd: com.apple.rtfd, package 1, application 0",
                                "plain: public.folder, package 0, application 0",
                                "NativeFileTypes.app: com.apple.application-bundle, package 1, application 1",
                                "notifications 1", "file types finished"]
                    label = "file-types-and-bundles-recognized"
                else:
                    expected = [what + " comes back" for what in ("string", "change count", "two strings", "address", "data",
                                                                  "picture", "name", "general after all")] + ["pasteboard finished"]
                    label = "pasteboard-round-trips"
                check(label, result.returncode == 0 and [line for line in expected if line not in lines] == [],
                      ([line for line in expected if line not in lines], result.stdout[-900:], result.stderr[-800:]))

    @suite.parallel
    def overlay_input(check, execute):
        from verify_overlay_input import run as verify_overlay_input
        for name, pixels, success in (
            ("touch-routed-offset-window-and-live-backdrop", True, "nested button changed, both backgrounds blurred inside rounded mask"),
            ("dual-surface-drag-history-and-frame-driven-taps", False, "two live surfaces, mid-load direction reversal, five short menu taps"),
        ):
            with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
                folder = Path(directory)
                try:
                    verify_overlay_input(folder, pixels, RUNNER, shim, offset_window=True, landscape=True,
                                         scene=scene_host, cache=args.cache, live=True, busy=not pixels)
                    passed, detail = True, success
                except (RuntimeError, OSError, subprocess.TimeoutExpired) as exc:
                    passed, detail = False, str(exc)
                for file in ("run.log", "metadata.json", "drag.json", "drag-timing.json"):
                    if (folder / file).is_file():
                        shutil.copyfile(folder / file, REPORTS / f"native-dyld-{name}-{file}")
                check(name, passed, detail)

    @suite.timed
    def redraw(check, execute):
        redraw = build_system_sample("NativeViewRedraw", "view_redraw.m", *uikit)

        def draws():
            with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
                result = execute("view-redraw", scene_host, "--client-app", redraw, "--dyld-cache", args.cache, "--dyld-start",
                                 "--launchd-service", "com.apple.frontboard.systemappservices", "--device-state", Path(directory) / "device",
                                 "--shim", shim, "--capture-frame", Path(directory) / "redraw.bmp", "--capture-frame-count", "12",
                                 "--exec-timeout-ms", "20000", "--", "dev.ipaworkbench.native.nativeviewredraw")
            text = result.stdout + result.stderr
            valid = result.returncode == 0 and re.search(r"\d+ draws, (?:no long wait|a long wait)", text)
            return valid, " draws, no long wait" in text, {"draws": result.stdout, "timing": re.findall(r"redraw: .*", text)}
        check.measure("rapid-view-redraw-releases-backing-stores", draws)

    @suite.parallel
    def window_contents(check, execute):
        contents = build_system_sample("NativeWindowContents", "window_contents.m", *uikit)
        for mode in ("recorded", "gpu"):
            with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
                folder = Path(directory)
                result = execute("window-contents-" + mode, scene_host, "--client-app", contents, "--dyld-cache", args.cache,
                                 "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                                 "--device-state", folder / "device", "--shim", shim, "--hidden-window", "--mute-audio",
                                 *(("--diag-env", "IPA_GPU_WINDOWS=0") if mode == "recorded" else ()),
                                 "--capture-frame", folder / "image.bmp", "--exec-timeout-ms", "15000",
                                 "--", "dev.ipaworkbench.native.nativewindowcontents")
                seen = []
                if (folder / "image.bmp").exists():
                    with (folder / "image.bmp").open("rb") as stream:
                        if struct.unpack_from("<ii", stream.read(54), 18) == (1170, -2532):
                            # The background, an orange label, a page control narrower than its
                            # content (a layer of it is 2^66 points away) and one that is wider,
                            # then a black and a white icon of 156 pixels with gray and alpha.
                            # Then the blue of a Display P3 image: CA::OGL matches its color
                            # when the device tree names an ASTC GPU (mig.cpp graphics_product).
                            for x, y in ((380, 30), (6, 203), (136, 345), (10, 415), (10, 485), (121, 485), (80, 148)):
                                stream.seek(54 + 4 * (y * 3 * 1170 + x * 3))
                                seen.append(tuple(stream.read(3)[::-1]))
                wanted = ((221, 228, 234), (255, 80, 0), (127, 127, 127), (127, 127, 127), (0, 0, 0), (240, 240, 240), (26, 128, 204))
                check("window-contents-" + mode, len(seen) == len(wanted) and
                      all(abs(s - t) <= (16 if t == 240 else 2) for at, to in zip(seen, wanted) for s, t in zip(at, to)),
                      {"pixels": seen, "tail": result.stderr[-400:]})
        # A wait for other threads never holds IPC: they may need it inside a host call.
        bridge = build_system_sample("NativeRestartableBridge", "restartable_bridge.m", *uikit)
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            try:
                result = execute("restartable-bridge", scene_host, "--client-app", bridge, "--dyld-cache", args.cache,
                                 "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                                 "--device-state", Path(directory) / "device", "--shim", shim, "--hidden-window",
                                 "--mute-audio", "--exec-timeout-ms", "12000", "--",
                                 "dev.ipaworkbench.native.nativerestartablebridge")
                passed = bool(re.search(r"PASS restartable synchronize flushes=[1-9]\d+ suspend result=0 ", result.stdout))
                detail = (result.stdout + result.stderr)[-400:]
            except subprocess.TimeoutExpired:
                passed, detail = False, "the runner is stuck"
            check("waits-for-threads-in-host-calls-release-ipc", passed, detail)

    @suite.timed
    def window_timing(check, execute):
        if args.only != "quiet":
            window_animation(check, execute)
        if args.only != "concurrent":
            paced_window(check, execute)

    def window_animation(check, execute):
        # Metal layers in parts of a window: each keeps its place in the tree and
        # the window is drawn once for each step of the App (window_drawables.m).
        drawables = build_system_sample("NativeWindowDrawables", "window_drawables.m", *uikit, "-framework", "Metal")

        def layers():
            with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
                folder = Path(directory)
                result = execute("window-drawables", scene_host, "--client-app", drawables, "--dyld-cache", args.cache,
                                 "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                                 "--device-state", folder / "device", "--shim", shim, "--hidden-window", "--mute-audio",
                                 "--diag-env", "IPA_TRACE_GPU_WINDOWS=1", "--capture-frame", folder / "image.bmp",
                                 "--capture-frame-count", "2", "--capture-frame-interval-ms", "60000",
                                 "--exec-timeout-ms", "14000", "--", "dev.ipaworkbench.native.nativewindowdrawables")
                images = sorted(folder.glob("image*.bmp"), key=lambda f: f.stat().st_mtime)
                seen = []
                if images:
                    with images[-1].open("rb") as stream:
                        if struct.unpack_from("<ii", stream.read(54), 18) == (1170, -2532):
                            for x, y in ((30, 170), (90, 170), (150, 170), (270, 170), (12, 201), (30, 270), (180, 205),
                                         (150, 240), (270, 240), (330, 240), (230, 340), (290, 340), (205, 304),
                                         (30, 490), (90, 490), (200, 440), (200, 480),
                                         (30, 560), (90, 560), (150, 560), (210, 560)):
                                stream.seek(54 + 4 * ((y * 3 + 1) * 1170 + x * 3 + 1))
                                seen.append(tuple(stream.read(3)[::-1]))
                blue, orange, behind = (26, 77, 204), (255, 128, 26), (229, 242, 255)
                wanted = (blue, orange, (178, 147, 140), (64, 26, 13), behind, (89, 149, 231), behind,
                          blue, orange, blue, (0, 255, 0), (0, 0, 0), (170, 170, 170),
                          (128, 160, 230), (242, 185, 141), blue, orange,
                          (89, 149, 231), (255, 188, 89), blue, orange)
                frames = result.stderr.count("[gpu-windows] windows=1")
            valid = (result.returncode == 124 and "steps done" in result.stdout and len(seen) == len(wanted) and
                     all(abs(s - t) <= 2 for at, to in zip(seen, wanted) for s, t in zip(at, to)) and
                     "cannot be queued" not in result.stderr and frames > 0)
            return valid, 120 <= frames <= 300, {"pixels": seen, "frames": frames, "tail": result.stderr[-400:]}
        check.measure("drawables-inside-a-window-on-the-gpu", layers)

        # A UIView animation runs without commits: frames of its own while it
        # lasts, its end on time, and none afterwards.
        animated = build_system_sample("NativeWindowAnimation", "window_animation.m", *uikit)

        def animation():
            with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
                folder = Path(directory)
                result = execute("window-animation", scene_host, "--client-app", animated, "--dyld-cache", args.cache,
                                 "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                                 "--device-state", folder / "device", "--shim", shim, "--hidden-window", "--mute-audio",
                                 "--frame-timings", folder / "timing.csv", "--exec-timeout-ms", "12000",
                                 "--", "dev.ipaworkbench.native.nativewindowanimation", timing=True)
                times = []
                if (folder / "timing.csv").is_file():
                    with (folder / "timing.csv").open(encoding="utf8") as stream:
                        times = [int(row["dxgi_present_us"]) / 1e6 for row in csv.DictReader(stream)]
                moving = [t for t in times if times[-1] - t < 1.9]
            valid = (result.returncode == 124 and times and "animation end finished=1" in result.stdout and
                     "rested" in result.stdout)
            return valid, 60 <= len(moving) <= 130 and len(times) - len(moving) <= 25, {
                "frames": len(times), "moving": len(moving), "tail": (result.stdout + result.stderr)[-400:]}
        check.measure("window-animation-draws-itself-and-rests", animation)

        # The drawables of the display come back three seconds late: the main
        # thread keeps its events, and the GPU draws the windows afterwards.
        stalled = build_system_sample("NativeWindowGpuStall", "window_gpu_stall.m", *uikit)

        def gpu_stall():
            with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
                result = execute("window-gpu-stall", scene_host, "--client-app", stalled, "--dyld-cache", args.cache,
                                 "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                                 "--device-state", Path(directory) / "device", "--shim", shim, "--hidden-window", "--mute-audio",
                                 "--diag-env", "IPA_TRACE_GPU_WINDOWS=1", "--exec-timeout-ms", "18000",
                                 "--", "dev.ipaworkbench.native.nativewindowgpustall")
                during, _, after = result.stderr.partition("stall begins")[2].partition("stall ends")
                ticks = re.search(r"animation end finished=1 ticks=(\d+)", result.stdout)
                frames = [part.count("[gpu-windows] windows=1") for part in (during, after)]
            valid = (result.returncode == 124 and ticks and during and after and frames[0] <= 4 and
                     "drawn as bitmaps" not in result.stderr)
            return valid, bool(ticks and int(ticks[1]) >= 75 and frames[1] >= 20), {
                "ticks": int(ticks[1]) if ticks else None, "frames": frames, "tail": (result.stdout + result.stderr)[-400:]}
        check.measure("a-busy-gpu-delays-window-frames-only", gpu_stall)

    def paced_window(check, execute):
        # One picture for each refresh, at even times, also beside a video whose pictures come just before the refresh.
        paced = build_system_sample("NativePacedWindows", "paced_windows.m", *uikit)

        def pictures_per_refresh():
            with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
                # Test the two producers racing the same 60 Hz refresh.
                # Keep the whole 390 x 844 point scene and the 320 x 180
                # video. Rasterize at 2x on the CPU so WARP can keep up
                # without changing the 3 ms presentation deadline.
                display = []
                if os.environ.get("IPA_D3D12_WARP"):
                    settings = Path(directory) / "display.json"
                    settings.write_text(json.dumps(dict(profile="custom", width=390, height=844, refresh_hz=60)))
                    display = ["--display-settings", settings]
                result = execute("paced-windows", scene_host, *display, "--client-app", paced, "--dyld-cache", args.cache,
                                 "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                                 "--device-state", Path(directory) / "device", "--shim", shim, "--hidden-window", "--mute-audio",
                                 "--diag-env", "IPA_TRACE_GPU_WINDOWS=1", "--exec-timeout-ms", "18000",
                                 "--", "dev.ipaworkbench.native.nativepacedwindows", timing=True)
                pictures = [tuple(map(float, found)) for found in re.findall(
                    r"step=([\d.]+) composed=([\d.]+) due=([\d.]+) shown=([\d.]+)", result.stderr)][60:]
                steps, late = len({picture[0] for picture in pictures}), sum(shown - due > .003 for _, _, due, shown in pictures)
            valid = (result.returncode == 0 and "PASS paced windows" in result.stdout and steps > 0 and
                     len(pictures) - steps <= steps // 20 and all(due > 0 for _, _, due, _ in pictures))
            return valid, steps >= 200 and late <= len(pictures) // 10, {
                "pictures": len(pictures), "steps": steps, "late": late, "tail": (result.stdout + result.stderr)[-400:]}
        check.measure("windows-one-even-picture-for-each-refresh", pictures_per_refresh)

    @suite.parallel
    def updates(check, execute):
        in_place = build_system_sample("NativeFilterInPlace", "filter_in_place.m", *uikit)
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            folder = Path(directory)
            result = execute("filter-in-place", scene_host, "--client-app", in_place, "--dyld-cache", args.cache,
                             "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                             "--device-state", folder / "device", "--shim", shim, "--hidden-window", "--mute-audio",
                             "--capture-frame", folder / "image.bmp", "--capture-frame-count", "8",
                             "--exec-timeout-ms", "20000", "--", "dev.ipaworkbench.native.nativefilterinplace")
            seen = []
            for image in sorted(folder.glob("image*.bmp"), key=lambda f: f.stat().st_mtime):
                with image.open("rb") as stream:
                    if struct.unpack_from("<ii", stream.read(54), 18) != (1170, -2532): break
                    colors = []
                    for x, y in ((150, 200), (150, 500), (10, 2)):
                        stream.seek(54 + 4 * (y * 3 * 1170 + x * 3))
                        # Half of 255 becomes 127 on a GPU and 128 on WARP.
                        colors.append(stream.read(3)[::-1].hex().replace("80", "7f"))
                    seen.append(colors)
            red, green, gray = "7f0000", "007f00", "7f7f7f"
            check("filters-that-change-in-place-keep-their-picture-until-set", result.returncode == 0 and
                  seen == [[red, red, gray], [red, red, "ffffff"], [green, green, gray]],
                  {"colors": seen, "tail": (result.stdout + result.stderr)[-400:]})
        hidden = build_system_sample("NativeHiddenUpdates", "hidden_updates.m", *uikit)
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            folder = Path(directory)
            result = execute("hidden-updates", scene_host, "--client-app", hidden, "--dyld-cache", args.cache,
                             "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                             "--device-state", folder / "device", "--shim", shim, "--hidden-window", "--mute-audio",
                             "--capture-frame", folder / "image.bmp", "--capture-frame-count", "16",
                             "--report", folder / "run.json", "--exec-timeout-ms", "20000",
                             "--", "dev.ipaworkbench.native.nativehiddenupdates")
            report = folder / "run.json"
            client = json.loads(report.read_text(encoding="utf8")).get("client", {}) if report.exists() else {}
            seen = []
            for i in range(1, 14):
                image = folder / ("image.bmp" if i == 1 else f"image-{i}.bmp")
                if not image.exists():
                    break
                with image.open("rb") as stream:
                    if struct.unpack_from("<ii", stream.read(54), 18) != (1170,-2532):
                        break
                    colors = []
                    for x in (300,810):
                        stream.seek(54+4*(600*1170+x))
                        colors.append(stream.read(4).hex())
                    seen.append(colors)
            red, green, blue, white, black = "0000ffff", "00ff00ff", "ff0000ff", "ffffffff", "000000ff"
            expected = [[red,black], [white,black], [white,blue], [green,blue], [white,blue], [white,red],
                        [blue,red], [white,red], [black,red], [white,red], [red,red], [white,red], [green,red]]
            check("hidden-descendants-reveal-sibling-reparent-and-removal",
                  result.returncode == 0 and "PASS hidden commits" in result.stdout and seen == expected and
                  client.get("presented_frames") == 13 and client.get("software_duplicates") == 0,
                  {"colors": seen, "frames": client.get("presented_frames"),
                   "duplicates": client.get("software_duplicates"), "tail": result.stderr[-400:]})
        clipped = build_system_sample("NativeClippedUpdates", "clipped_updates.m", *uikit)
        for mode in ("recorded", "gpu"):
            with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
                folder = Path(directory)
                result = execute("clipped-updates-" + mode, scene_host, "--client-app", clipped, "--dyld-cache", args.cache,
                                 "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                                 "--device-state", folder / "device", "--shim", shim, "--hidden-window", "--mute-audio",
                                 "--diag-env", f"IPA_GPU_WINDOWS={int(mode == 'gpu')}",
                                 "--capture-frame", folder / "image.bmp", "--capture-frame-count", "24",
                                 "--report", folder / "run.json", "--exec-timeout-ms", "24000",
                                 "--", "dev.ipaworkbench.native.nativeclippedupdates")
                report = folder / "run.json"
                client = json.loads(report.read_text(encoding="utf8")).get("client", {}) if report.exists() else {}
                # Cell, sibling, overflow, last visible point at the bottom and at the right edge.
                points = [(95, 180), (275, 180), (95, 385), (95, 279), (179, 180)]
                palette = {red: "R", green: "G", blue: "B", black: "K", white: "W"}
                expected = ("KRWKK KBWKK GBWKK RBWKK KBWKK KGWKK RGWKK BGWKK KGWKK KGBKK KGWKK "
                            "BGWKK KGWKK KGWBK KGWRK RGWKK BGWKK KGWKK KGWKB KGWKG KGWKK").split()
                seen = []
                for i in range(1, 25):
                    image = folder / ("image.bmp" if i == 1 else f"image-{i}.bmp")
                    if not image.exists():
                        break
                    with image.open("rb") as stream:
                        if struct.unpack_from("<ii", stream.read(54), 18) != (1170, -2532):
                            break
                        colors = []
                        for x, y in points:
                            stream.seek(54 + 4 * ((3*y + 1)*1170 + 3*x + 1))
                            colors.append(palette.get(stream.read(4).hex(), "?"))
                        colors = "".join(colors)
                        # The bitmap path compares and drops a commit that changes
                        # nothing visible. The GPU path presents it again.
                        if mode == "recorded" or not seen or colors != seen[-1]:
                            seen.append(colors)
                check("clipped-descendants-overflow-sibling-transform-and-one-point-edges-" + mode,
                      result.returncode == 0 and "PASS clipped descendants" in result.stdout and seen == expected and
                      (client.get("presented_frames") == len(expected) if mode == "recorded" else
                       len(expected) <= client.get("presented_frames", 0) <= 24) and 0 <= client.get("software_duplicates", -1) <= 2,
                      {"colors": seen, "frames": client.get("presented_frames"),
                       "duplicates": client.get("software_duplicates"), "tail": result.stderr[-400:]})

    @suite.parallel
    def regions(check, execute):
        from verify_plane_reuse import (inspect_bitmap_refresh, inspect_delayed_tile, inspect_hidden_overlay,
                                        inspect_paint, inspect_planes)
        # verify_region_settings builds a different NativeRegion.app, including its own plist.
        region = build_system_sample("NativeRegion", "software_damage.m", *uikit, output_dir=APP.parent / "damage")
        for mode in ("blur", "plain"):
            diagnostics = ["--diag-env", "IPA_GPU_WINDOWS=0", "--diag-env", "IPA_CHECK_SOFTWARE_DAMAGE=1",
                           "--diag-env", "IPA_TRACE_CA_COMMITS=1"]
            if mode == "plain":
                diagnostics.extend(["--diag-env", "TEST_PLAIN_REGION=1"])
            with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
                folder = Path(directory)
                result = execute("region-" + mode, scene_host, "--client-app", region, "--dyld-cache", args.cache,
                                 "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                                 "--device-state", folder / "device", "--shim", shim, "--hidden-window", "--mute-audio",
                                 "--frame-timings", folder / "timing.csv", "--frame-hashes",
                                 "--report", folder / "run.json", "--exec-timeout-ms", "30000",
                                 *diagnostics, "--", "dev.ipaworkbench.native.nativeregion")
                comparisons = [dict(re.findall(r"(\w+)=(\d+)", line)) for line in result.stderr.splitlines()
                               if line.startswith("[ca-damage]")]
                frames = [int(r["frame"]) for r in comparisons]
                expected = [2, 3, 4, 5, 7, 12] + ([13, 14, 15, 18, 19] if mode == "plain" else []) + [20, 21]
                timing = folder / "timing.csv"
                rows = list(csv.DictReader(timing.read_text().splitlines())) if timing.exists() else []
                check("software-clipped-rgba-and-fallback-" + mode,
                      result.returncode == 0 and "software region sequence complete" in result.stdout
                      and len(rows) == 25 and all(len(r["rgb_sha256"]) == 64 for r in rows)
                      and frames == expected and all(r["equal"] == "1" and r["first"] == r["bytes"] == "11849760"
                                                     for r in comparisons),
                      {"frames": len(rows), "compared": comparisons, "tail": result.stderr[-300:]})
        refresh = build_system_sample("NativeBitmapRefresh", "own_content.m", "-DTEST_BITMAP_REFRESH", *uikit)
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            folder = Path(directory)
            result = execute("bitmap-refresh", scene_host, "--client-app", refresh, "--dyld-cache", args.cache,
                             "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                             "--device-state", folder / "device", "--shim", shim, "--hidden-window", "--mute-audio",
                             "--capture-frame", folder / "frame.bmp", "--capture-frame-count", "16",
                             "--report", folder / "run.json", "--exec-timeout-ms", "25000",
                             "--", "dev.ipaworkbench.native.nativebitmaprefresh",
                             env=dict(os.environ, IPA_TRACE_OVERLAY="1"))
            passed, detail = inspect_bitmap_refresh(folder, result.stderr)
            check("metal-refresh-same-image-and-changed-first-boundary-last-pixels",
                  result.returncode == 0 and "PASS bitmap refresh" in result.stdout and passed,
                  {"pixels": detail, "tail": result.stderr[-300:]})
        paint = build_system_sample("NativeOwnContent", "own_content.m", *uikit)
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            folder = Path(directory)
            result = execute("own-content", scene_host, "--client-app", paint, "--dyld-cache", args.cache,
                             "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                             "--device-state", folder / "device", "--shim", shim, "--hidden-window", "--mute-audio",
                             "--capture-frame", folder / "frame.bmp", "--capture-frame-count", "30",
                             "--report", folder / "run.json", "--exec-timeout-ms", "25000",
                             "--", "dev.ipaworkbench.native.nativeowncontent",
                             env=dict(os.environ, IPA_TRACE_OVERLAY="1"))
            passed, detail = inspect_paint(folder, result.stderr)
            check("metal-own-background-reuse-and-selective-clipped-corners",
                  result.returncode == 0 and "PASS nested container paints" in result.stdout and passed,
                  {"pixels": detail, "tail": result.stderr[-300:]})
        delayed = build_system_sample("NativeDelayedTile", "hidden_updates.m",
                                      "-DTEST_HIDDEN_OVERLAY", "-DTEST_DELAYED_TILE", *uikit)
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            folder = Path(directory)
            result = execute("delayed-tile", scene_host, "--client-app", delayed, "--dyld-cache", args.cache,
                             "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                             "--device-state", folder / "device", "--shim", shim, "--hidden-window", "--mute-audio",
                             "--capture-frame", folder / "frame.bmp", "--capture-frame-count", "12",
                             "--report", folder / "run.json", "--exec-timeout-ms", "25000",
                             "--", "dev.ipaworkbench.native.nativedelayedtile",
                             env=dict(os.environ, IPA_TRACE_OVERLAY="1"))
            passed, detail = inspect_delayed_tile(folder, result.stderr)
            check("metal-delayed-first-drawable-preserves-children-and-srgb-fallback",
                  result.returncode == 0 and "PASS delayed tile" in result.stdout and passed,
                  {"pixels": detail, "tail": result.stderr[-300:]})
        overlay = build_system_sample("NativeHiddenOverlay", "hidden_updates.m", "-DTEST_HIDDEN_OVERLAY", *uikit)
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            folder = Path(directory)
            result = execute("hidden-overlay", scene_host, "--client-app", overlay, "--dyld-cache", args.cache,
                             "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                             "--device-state", folder / "device", "--shim", shim, "--hidden-window", "--mute-audio",
                             "--capture-frame", folder / "frame.bmp", "--capture-frame-count", "24",
                             "--report", folder / "run.json", "--exec-timeout-ms", "25000",
                             "--", "dev.ipaworkbench.native.nativehiddenoverlay")
            passed, detail = inspect_hidden_overlay(folder)
            check("metal-first-composition-hidden-commits-scroll-and-live-tile",
                  result.returncode == 0 and "PASS hidden commits" in result.stdout and passed,
                  {"pixels": detail, "tail": result.stderr[-300:]})
        reuse = build_system_sample("NativePlaneReuse", "plane_reuse.m", *uikit)
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            folder = Path(directory)
            result = execute("plane-reuse", scene_host, "--client-app", reuse, "--dyld-cache", args.cache,
                             "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                             "--device-state", folder / "device", "--shim", shim, "--hidden-window", "--mute-audio",
                             "--capture-frame", folder / "frame.bmp", "--capture-frame-count", "32",
                             "--report", folder / "run.json",
                             "--exec-timeout-ms", "25000", "--", "dev.ipaworkbench.native.nativeplanereuse")
            passed, detail = inspect_planes(folder)
            check("metal-plane-reordering-descendants-and-restored-mask",
                  result.returncode == 0 and "plane changes complete" in result.stdout and passed,
                  {"pixels": detail, "tail": result.stderr[-300:]})
        # proc_pidinfo of another task (proc_info.c CHECK_SAME_USER): the scene
        # host, found through its RunningBoard service.

    @suite.parallel
    def graphics(check, execute):
        peer_info = build_system_sample("NativeProcessPeerInfo", "process_peer_info.c")
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            result = execute("process-peer-info", scene_host, "--client-app", peer_info, "--dyld-cache", args.cache,
                             "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices", "--device-state",
                             Path(directory) / "device", "--shim", shim, "--exec-timeout-ms", "30000", "--",
                             "dev.ipaworkbench.native.nativeprocesspeerinfo")
        check("proc-pidinfo-of-another-task-and-missing-pid",
              "peer bsdinfo ok shortinfo ok, missing 0 errno 3" in result.stdout + result.stderr,
              (result.stdout + result.stderr)[-500:])
        # SpriteKit: precompiled-library pipeline reflection, reversed depth
        # range and negative-height viewports, scene updates and an action.
        sprite = build_system_sample("NativeSpriteKit", "spritekit_scene.m", *uikit, "-framework", "SpriteKit")
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            result = execute("spritekit", scene_host, "--client-app", sprite, "--dyld-cache", args.cache, "--dyld-start",
                             "--launchd-service", "com.apple.frontboard.systemappservices", "--device-state",
                             Path(directory) / "device", "--shim", shim, "--hidden-window",
                             "--exec-timeout-ms", "30000", "--", "dev.ipaworkbench.native.nativespritekit")
        check("spritekit-scene-reflection-flipped-viewport-and-action",
              "spritekit verified" in result.stdout + result.stderr, (result.stdout + result.stderr)[-500:])
        # SceneKit: its uber shader compiled from source by the device's Metal
        # compiler (MetalFrontend.m), struct reflection, 30 frames of a lit box.
        scene = build_system_sample("NativeSceneKit", "scenekit_scene.m", *uikit, "-framework", "SceneKit")
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            result = execute("scenekit", scene_host, "--client-app", scene, "--dyld-cache", args.cache, "--dyld-start",
                             "--launchd-service", "com.apple.frontboard.systemappservices", "--device-state",
                             Path(directory) / "device", "--shim", shim, "--hidden-window",
                             "--exec-timeout-ms", "60000", "--", "dev.ipaworkbench.native.nativescenekit")
        check("scenekit-source-shaders-by-device-compiler-and-frames",
              "scenekit verified" in result.stdout + result.stderr, (result.stdout + result.stderr)[-500:])
        # OpenGL ES 2 through AppleMetalGLRenderer: GL IR made AIR by the
        # device's GL front end (MetalFrontend.m), a texture through a varying,
        # per-vertex colours, a depth test and geometry at z < 0 (OpenGL clip space).
        gles = build_system_sample("NativeGLES", "gles_draw.m", *uikit, "-framework", "OpenGLES")
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            result = execute("gles", scene_host, "--client-app", gles, "--dyld-cache", args.cache, "--dyld-start",
                             "--launchd-service", "com.apple.frontboard.systemappservices", "--device-state",
                             Path(directory) / "device", "--shim", shim, "--hidden-window",
                             "--exec-timeout-ms", "30000", "--", "dev.ipaworkbench.native.nativegles")
        check("gles-shaders-texture-depth-and-gl-clip-space",
              "gles verified" in result.stdout + result.stderr, (result.stdout + result.stderr)[-500:])
        # Rendering to a texture, blending, glGenerateMipmap, glDrawElements, a
        # mat4 uniform, a scissored clear (the renderer's clear quad) and a point
        # sprite whose gl_PointCoord shows the orientation of the drawable
        # (yInvert, pointCoordYFlipEnabled, usageFlags bit 7).
        offscreen = build_system_sample("NativeGLESOffscreen", "gles_offscreen.m", *uikit, "-framework", "OpenGLES")
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            result = execute("gles-offscreen", scene_host, "--client-app", offscreen, "--dyld-cache", args.cache, "--dyld-start",
                             "--launchd-service", "com.apple.frontboard.systemappservices", "--device-state",
                             Path(directory) / "device", "--shim", shim, "--hidden-window",
                             "--exec-timeout-ms", "30000", "--", "dev.ipaworkbench.native.nativeglesoffscreen")
        check("gles-render-to-texture-mipmaps-scissor-and-point-sprites",
              "gles offscreen verified" in result.stdout + result.stderr, (result.stdout + result.stderr)[-500:])
        # Two threads, each with a context, make the same new depth and stencil state at once.
        threads = build_system_sample("NativeGLESThreads", "gles_threads.m", *uikit, "-framework", "OpenGLES", "-framework", "Metal")
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            result = execute("gles-threads", scene_host, "--client-app", threads, "--dyld-cache", args.cache, "--dyld-start",
                             "--launchd-service", "com.apple.frontboard.systemappservices", "--device-state",
                             Path(directory) / "device", "--shim", shim, "--hidden-window",
                             "--exec-timeout-ms", "60000", "--", "dev.ipaworkbench.native.nativeglesthreads")
        check("gles-two-threads-share-depth-and-sampler-states",
              result.returncode == 0 and "PASS gles threads" in result.stdout, (result.stdout + result.stderr)[-900:])
        # The same API on the screen: the images that a thread presents to a
        # CAEAGLLayer show one after the other, red, green and blue with a black
        # lower left quarter, in their place of the white window. Then nothing
        # shows them, and the renderer draws to a texture over a private buffer.
        on_screen = build_system_sample("NativeGLESWindow", "gles_window.m", *uikit, "-framework", "OpenGLES")
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            folder = Path(directory)
            result = execute("gles-window", scene_host, "--client-app", on_screen, "--dyld-cache", args.cache, "--dyld-start",
                             "--launchd-service", "com.apple.frontboard.systemappservices", "--device-state",
                             folder / "device", "--shim", shim, "--hidden-window", "--mute-audio",
                             "--capture-frame", folder / "frame.bmp", "--capture-frame-count", "12",
                             "--exec-timeout-ms", "30000", "--", "dev.ipaworkbench.native.nativegleswindow")
            shown = []
            for path in [folder / "frame.bmp", *(folder / f"frame-{i}.bmp" for i in range(2, 13))]:
                if not path.exists(): break
                data = path.read_bytes()
                colors = [data[54 + (y * 1170 + x) * 4:][:3][::-1].hex() for x, y in
                          ((330, 630), (650, 630), (330, 950), (650, 950), (290, 700), (700, 700))]
                if not shown or colors != shown[-1]: shown.append(colors)
        check("gles-images-of-a-thread-show-and-drawing-goes-on-without-surfaces",
              result.returncode == 0 and "gles window verified" in result.stdout and
              shown == [["ffffff"] * 6] + [[c, c, "000000", c, "ffffff", "ffffff"] for c in ("ff0000", "00ff00", "0000ff")],
              {"shown": shown, "tail": (result.stdout + result.stderr)[-400:]})
        # Twelve pictures in one pass of the main run loop, and twelve from a thread while the main thread is busy: each
        # waits for a refresh of the display at most, not for the whole second of the layer (gles_burst.m).
        burst = build_system_sample("NativeGLESBurst", "gles_burst.m", *uikit, "-framework", "OpenGLES", "-framework", "IOSurface", "-fobjc-arc")

        def bursts():
            with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
                result = execute("gles-burst", scene_host, "--client-app", burst, "--dyld-cache", args.cache, "--dyld-start",
                                 "--launchd-service", "com.apple.frontboard.systemappservices", "--device-state",
                                 Path(directory) / "device", "--shim", shim, "--hidden-window", "--mute-audio",
                                 "--exec-timeout-ms", "60000", "--", "dev.ipaworkbench.native.nativeglesburst")
            return gles_burst_result(result)
        check.measure("gles-many-pictures-at-once-wait-for-the-display-only", bursts)
        # The preview of a video editor goes on after the page that covered it is closed: the view of a CAEAGLLayer
        # leaves the window, is covered, and gets its renderbuffer or its context anew. After each of these the layer
        # shows a color that was not there before, and none of its surfaces, which are linear, says that it is tiled:
        # GLEngine takes the next surface only when that answer is the one of the first (gles_return.m).

    @suite.parallel
    def gles_return(check, execute):
        returning = build_system_sample("NativeGLESReturn", "gles_return.m", *uikit, "-framework", "OpenGLES", "-framework", "IOSurface")
        # Once more with the first storage from a thread, that commits it itself: no commit of the main thread follows.
        for thread in (False, True):
            with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
                folder = Path(directory)
                report = folder / "run.json"
                done = threading.Event()
                # Cover the whole 60 s run at the display's 60 Hz. A color
                # can last just one presentation once the sample sees it.
                with ThreadPoolExecutor(max_workers=1) as reader:
                    pictures = reader.submit(gles_screen_colors, folder, done)
                    try:
                        result = execute("gles-return" + ("-thread" if thread else ""), scene_host, "--client-app", returning,
                                         "--dyld-cache", args.cache, "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                                         "--device-state", folder / "device", "--shim", shim, "--hidden-window", "--mute-audio",
                                         "--capture-frame", folder / "frame.bmp", "--capture-frame-count", 60 * 60, "--report", report,
                                         "--exec-timeout-ms", "60000", *(["--diag-env", "GLES_THREAD=1"] if thread else []),
                                         "--", "dev.ipaworkbench.native.nativeglesreturn")
                    finally:
                        done.set()
                    shown, captured = pictures.result()
                pair = json.loads(report.read_bytes()) if report.exists() else {}
                presented = pair.get("client", {}).get("presented_frames")
            check("gles-layer-shows-what-a-thread-commits" if thread else "gles-layer-shows-new-pictures-after-its-view-was-away", result.returncode == 0 and "PASS gles return" in result.stdout and
                  captured == presented and shown == ["ff0000", "00ff00", "0000ff", "ffff00", "ff00ff", "00ffff"],
                  {"shown": shown, "captured": captured, "presented": presented,
                   "said": re.findall(r"^(?:right|WRONG|PASS|FAIL|no |display ).*", result.stdout, re.M), "tail": result.stderr[-400:]})
        # The functions of GLSL ES 3.00 and of the extensions of iOS, one by one, with highp and mediump, and every form
        # of vertex data: GL's own compiler calls AIR functions that no Metal source does.
        functions = build_system_sample("NativeGLESFunctions", "gles_functions.m", "-framework", "Foundation", "-framework", "OpenGLES", "-fobjc-arc")
        result = execute("gles-functions", functions, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        check("gles-every-shader-function-and-vertex-form", result.returncode == 0 and "PASS gles functions" in result.stdout,
              result.stdout[-1500:] + result.stderr[-1000:])
        # A stencil-only renderbuffer (MTLPixelFormatStencil8) as a clipping
        # mask, a depth test that a framebuffer without depth ignores, and a
        # packed GL_DEPTH24_STENCIL8_OES renderbuffer, which the renderer
        # stores as separate Depth32Float and Stencil8 textures (Metal.m).
        stencil = build_system_sample("NativeGLESStencil", "gles_stencil.m", *uikit, "-framework", "OpenGLES")
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            result = execute("gles-stencil", scene_host, "--client-app", stencil, "--dyld-cache", args.cache, "--dyld-start",
                             "--launchd-service", "com.apple.frontboard.systemappservices", "--device-state",
                             Path(directory) / "device", "--shim", shim, "--hidden-window",
                             "--exec-timeout-ms", "30000", "--", "dev.ipaworkbench.native.nativeglesstencil")
        check("gles-stencil8-and-packed-depth-stencil-renderbuffers",
              "gles stencil verified" in result.stdout + result.stderr, (result.stdout + result.stderr)[-500:])
        overlay = build_system_sample("NativeMetalOverlay", "metal_window_overlay.m", "-framework", "UIKit",
                                      "-framework", "Metal", "-framework", "QuartzCore", "-framework", "CoreGraphics",
                                      "-framework", "Foundation", "-lobjc", "-fobjc-arc")
        with tempfile.TemporaryDirectory() as directory:
            capture = Path(directory) / "overlay.bmp"
            result = execute("metal-window-overlay", scene_host, "--client-app", overlay, "--dyld-cache", args.cache,
                             "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                             "--device-state", Path(directory) / "device", "--shim", shim, "--hidden-window",
                             "--capture-frame", capture, "--capture-frame-count", "32", "--", "dev.ipaworkbench.native.nativemetaloverlay")
            panel_states = []
            badges = []
            patterns = []
            overlay_sizes = []
            for i in range(1, 33):
                path = capture if i == 1 else capture.with_name(f"overlay-{i}.bmp")
                if not path.exists():
                    break
                data = path.read_bytes()
                w, h = struct.unpack_from("<ii", data, 18)
                if not overlay_sizes and (w, h) == (1170, -2532):
                    continue  # A software-window frame may precede the first drawable.
                overlay_sizes.append([w, -h])
                if (w, h) not in ((195, -422), (1170, -2532)):
                    break
                def bgra_at(x, y):
                    # Same centre of the original drawable texel after scaling.
                    scale = w // 195
                    offset = 54 + 4*((y*scale+scale//2)*w+x*scale+scale//2)
                    return data[offset:offset+4].hex()
                panel_states.append([bgra_at(2,2), bgra_at(30,40), bgra_at(18,28)])
                badges.append(bgra_at(42,52))
                patterns.append([bgra_at(x,y) for x,y in [(23,33),(53,33),(23,63),(53,63)]])
        blue = "ff0000ff"
        order = iter(overlay_sizes)
        check("metal-uikit-display-pixels-and-restored-paused-drawable",
              result.returncode == 0 and all(s in order for s in [[195,422], [1170,2532], [195,422],
                                                                  [1170,2532], [195,422]]) and
              len(overlay_sizes) == len(panel_states) and
              all(state[0] != "000000ff" for state in panel_states) and
              all(s == [1170,2532] for s,state in zip(overlay_sizes,panel_states) if state[1] != state[0]),
              list(zip(overlay_sizes,panel_states)))
        check("paused-metal-with-clipped-premultiplied-uikit-overlay", result.returncode == 0 and
              panel_states and panel_states[0] == [blue]*3 and
              [blue, "7f0080ff", blue] in panel_states and [blue]*3 in panel_states[2:], panel_states)
        red = "0000ffff"
        expected = [[blue, "7f8000ff", blue], [red, "00807fff", red], [red, "80007fff", red], [red]*3]
        remaining = iter(panel_states)
        check("independent-metal-drawables-in-sibling-and-foreground-window", result.returncode == 0 and
              all(state in remaining for state in expected) and panel_states[-1] == [red]*3 and
              all(badge == "ffffffff" for state, badge in zip(panel_states,badges) if state in expected[:3]) and
              badges[-1] == red, list(zip(panel_states,badges)))
        check("metal-overlay-image-orientation-and-group-opacity",
              result.returncode == 0 and ["0000ffff", "00807fff", "8080ffff", "0080ffff"] in patterns,
              patterns)
        remaining = iter(panel_states)
        check("full-frame-metal-overlay-background-cache-and-foreground-fallback",
              result.returncode == 0 and all([color]*3 in remaining for color in
                  ["80403fff", "80c0bfff", "c080bfff", "00ffffff", red]), panel_states)
        remaining = iter(panel_states)
        check("nested-metal-planes-ordered-bitmaps-update-and-hide",
              result.returncode == 0 and all(state in remaining for state in [
                  ["80007fff", "20c09fff", "40803fff"],
                  ["80007fff", "a0c01fff", "40803fff"],
                  ["80007fff", "a0805fff", "4000bfff"],
                  ["80007fff", "4000bfff", "4000bfff"], [red]*3]), panel_states)

    @suite.parallel
    def image_context(check, execute):
        ci_context = build_system_sample("NativeCoreImageContext", "core_image_context.m", "-framework", "Metal",
                                         "-framework", "CoreImage", "-framework", "CoreGraphics", "-framework", "Foundation", "-fobjc-arc")
        for mode in ("default", "software", "metal"):
            result = execute("coreimage-bitmap-" + mode, ci_context, "--dyld-cache", args.cache, "--dyld-start",
                             "--shim", shim, "--", mode)
            check("coreimage-bitmap-" + mode, result.returncode == 0 and
                  f"{mode} rendered 192 sRGB pixels including midtones and alpha" in result.stdout,
                  result.stdout + result.stderr[-1000:])
        core_image = build_system_sample("NativeMetalCoreImage", "metal_core_image.m", "-framework", "Foundation",
                                         "-framework", "Metal", "-framework", "CoreImage", "-framework", "CoreGraphics", "-framework", "IOSurface", "-fobjc-arc")
        result = execute("metal-core-image", core_image, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        check("coreimage-context-and-rejected-queue-priority-preserve-rendering", result.returncode == 0 and
              "GPU fill 64/64 passed" in result.stdout and
              "CoreImage context low=0" in result.stdout and "CoreImage context low=1" in result.stdout,
              result.stdout + result.stderr[-1000:])
        result = execute("metal-priority-invalid", core_image, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim,
                         "--", "invalid")
        check("metal-invalid-queue-priority-explicit-error", result.returncode == 134 and
              "invalid background GPU priority" in result.stderr, result.stderr[-1000:])
        result = execute("metal-core-image-render", core_image, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim,
                         "--", "render")
        check("coreimage-stitched-filter-pixels", result.returncode == 0 and
              result.stdout.count("CoreImage invert pixels 64/64 passed") == 2, result.stdout + result.stderr[-1000:])
        for mode, marker in [("reduce", "CoreImage area maximum pixel 255,0,0,255"),
                             ("gaussian", "Gaussian edge reversed=1 transition="),
                             ("surface", "IOSurface Metal CPU/GPU aliases, subsize, padding and purgeability passed")]:
            result = execute("metal-core-image-" + mode, core_image, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim,
                             "--", mode)
            check("coreimage-" + mode, result.returncode == 0 and marker in result.stdout, result.stdout + result.stderr[-1000:])
        events = build_system_sample("NativeMetalEvents", "metal_events.m", "-framework", "Foundation", "-framework", "Metal", "-fobjc-arc")
        result = execute("metal-events", events, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        check("metal-shared-events-listeners-and-gpu-waits", result.returncode == 0 and "metal events passed" in result.stdout,
              result.stdout + result.stderr[-1000:])
        lazy = build_system_sample("NativeLazyCommit", "lazy_commit.c")
        result = execute("lazy-commit", lazy, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        check("memory-large-private-allocations-commit-on-use", result.returncode == 0 and "lazy-commit ok" in result.stdout,
              result.stdout + result.stderr[-1000:])
        queues = build_system_sample("NativeImageQueueType", "image_queue_type.m", "-framework", "Foundation", "-framework", "QuartzCore", "-fobjc-arc")
        result = execute("image-queue-type", queues, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        check("image-queues-made-at-once-by-several-threads", result.returncode == 0 and "image-queue-type ok" in result.stdout,
              result.stdout + result.stderr[-1000:])
        timers = build_system_sample("NativeTimerPort", "timer_port.c")
        result = execute("timer-port", timers, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        check("mk-timer-port-has-one-message", result.returncode == 0 and "timer-port ok" in result.stdout,
              result.stdout + result.stderr[-1000:])
        fresh = build_system_sample("NativeFreshPages", "fresh_pages.c")
        result = execute("fresh-pages", fresh, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        check("stores-to-new-pages-stay-fast-while-the-map-changes", result.returncode == 0 and "fresh pages:" in result.stdout,
              result.stdout + result.stderr[-1000:])
        appending = build_system_sample("NativeAppendFile", "append_file.c")
        for place in ("memory", "volume"):
            with tempfile.TemporaryDirectory(prefix="ipa-append-file-") as directory:
                volume = ["--device-state", Path(directory) / "device"] if place == "volume" else []
                result = execute("append-file-" + place, appending, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim, *volume)
            check("writes-that-make-a-file-longer-" + place, result.returncode == 0 and "append ok" in result.stdout,
                  result.stdout + result.stderr[-1000:])
        endpoints = build_system_sample("NativeEndpointRace", "endpoint_race.c")
        result = execute("endpoint-race", endpoints, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        check("launchd-endpoint-lookups-from-many-threads", result.returncode == 0 and "endpoint-race ok" in result.stdout,
              result.stdout + result.stderr[-1000:])
        forked = build_system_sample("NativeForkPorts", "fork_ports.c")
        result = execute("fork-ports", forked, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        check("denied-forks-keep-the-bootstrap-port", result.returncode == 0 and "fork ports passed" in result.stdout,
              result.stdout + result.stderr[-1000:])
        many = build_system_sample("NativeMetalManyQueues", "metal_many_queues.m", "-framework", "Foundation", "-framework", "Metal", "-fobjc-arc")
        result = execute("metal-many-queues", many, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        check("metal-more-queues-than-the-driver-makes", result.returncode == 0 and "metal many queues passed" in result.stdout,
              result.stdout + result.stderr[-1000:])
        arrays = build_system_sample("NativeMetalArgumentArrays", "metal_argument_arrays.m", "-framework", "Foundation", "-framework", "Metal", "-fobjc-arc")
        result = execute("metal-argument-arrays", arrays, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        check("metal-argument-buffer-arrays-indexed-at-run-time", result.returncode == 0 and
              "metal argument arrays passed" in result.stdout, result.stdout + result.stderr[-1000:])

    @suite.parallel
    def memory_warning(check, execute):
        warned = build_system_sample("NativeMemoryWarning", "memory_warning.c")
        result = execute("memory-warning", warned, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        check("memory-warning-above-80-percent-of-the-limit", result.returncode == 0 and "memory warning passed" in result.stdout,
              result.stdout + result.stderr[-1000:])
        cube = build_system_sample("NativeMetalCubeWrites", "metal_cube_writes.m", "-framework", "Foundation", "-framework", "Metal", "-fobjc-arc")
        result = execute("metal-cube-writes", cube, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        check("metal-cube-writes-faces-levels-arrays-and-mip-chain", result.returncode == 0 and
              "cube texture writes passed" in result.stdout, result.stdout + result.stderr[-1000:])
        packed = build_system_sample("NativeSharedExponent", "metal_shared_exponent.m", "-framework", "Foundation",
                                     "-framework", "Metal", "-fobjc-arc")
        result = execute("metal-shared-exponent", packed, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim,
                         "--mute-audio", "--fast-faults")
        check("metal-rgb9e5-partial-cube-write", result.returncode == 0 and
              "RGB9E5 partial cube writes verified" in result.stdout, result.stdout + result.stderr[-1000:])
        client = build_system_sample("NativeMetalClientMemory", "metal_client_memory.m", "-framework", "Foundation", "-framework", "Metal", "-fobjc-arc")
        result = execute("metal-client-memory", client, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        check("metal-client-memory-outlives-its-mapping", result.returncode == 0 and "client memory passed" in result.stdout,
              result.stdout + result.stderr[-1000:])

    @suite.parallel
    def filters(check, execute):
        filters = build_system_sample("NativeCoreImageFilters", "core_image_filters.m", "-framework", "Foundation",
                                      "-framework", "Metal", "-framework", "CoreImage", "-framework", "CoreGraphics", "-fobjc-arc")
        result = execute("core-image-filters", filters, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        # The compiler loads metal_stdlib from the system's prebuilt modules, or builds a missing one once: the headers
        # are read at most once per language version and math mode (12), and never in the second round of 24 libraries.
        modules = build_system_sample("NativeMetalSourceModules", "metal_source_modules.m", "-framework", "Foundation", "-framework", "Metal", "-fobjc-arc")
        compiled = execute("metal-source-modules", modules, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim, "--trace-kernel")
        opened = [line for line in (compiled.stdout + compiled.stderr).splitlines() if line.startswith("[vfs] open ")]
        prebuilt = sum("/prebuilt_implicit_modules/" in line and ".pcm" in line for line in opened)
        headers = sum("/include/metal/metal_stdlib " in line for line in opened)
        check("metal-source-uses-prebuilt-modules", compiled.returncode == 0 and "PASS Metal source in every version" in compiled.stdout
              and prebuilt > 0 and headers < 12, f"prebuilt {prebuilt}, headers {headers}\n" + compiled.stdout[-1500:])
        # Kernels an App compiled ahead of time (QQ's transparent videos): extern functions, linked by the device's compiler.
        kernels = build_system_sample("NativeCoreImageMetallibKernels", "core_image_metallib_kernels.m", "-framework", "Foundation",
                                      "-framework", "CoreImage", "-framework", "CoreGraphics", "-fobjc-arc")
        linked = execute("core-image-metallib-kernels", kernels, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        check("core-image-kernels-of-a-metal-library-link", linked.returncode == 0 and
              "PASS Core Image kernels of a Metal library" in linked.stdout, linked.stdout[-1500:] + linked.stderr[-1000:])
        # Every vertex format at odd offsets, per vertex, per instance and as a constant, up to the last byte of its buffer.
        # The memory of a texture in the arrangement that MTLTextureLayout tells, and the ASTC thumbnails that use it.
        # Draws that sample the texture they draw into see what it held before the pass, as with tile memory.
        for name, source, frameworks, expected in (
                ("metal-vertex-formats-read-at-any-offset-and-step", "metal_vertex_formats.m", ("Foundation", "Metal"), "PASS vertex formats"),
                ("metal-texture-layout-and-astc-thumbnails", "metal_texture_layout.m",
                 ("Foundation", "Metal", "CoreGraphics", "ImageIO", "QuartzCore"), "PASS texture layouts"),
                ("metal-pass-samples-its-target-as-it-was-before", "metal_feedback.m", ("Foundation", "Metal"), "PASS feedback")):
            stem = source.removesuffix(".m")
            judged_app = build_system_sample("Native" + stem.title().replace("_", ""), source,
                                             *(flag for framework in frameworks for flag in ("-framework", framework)), "-fobjc-arc")
            judged = execute(stem.replace("_", "-"), judged_app, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
            check(name, judged.returncode == 0 and expected in judged.stdout, judged.stdout[-1500:] + judged.stderr[-1000:])
        # CILenticularHaloGenerator puts its halo outside this small picture.
        empty = [name for name in re.findall(r"^drew (\S+) \S+ 0\.000 of it", result.stdout, re.M) if name != "CILenticularHaloGenerator"]
        check("every-built-in-core-image-filter-draws", result.returncode == 0 and "filters done" in result.stdout and
              result.stdout.count("\ndrew ") >= 225 and "color cube verified" in result.stdout and not empty,
              f"{empty} " + result.stdout[-1500:] + result.stderr[-1000:])

    @suite.exclusive
    def shared_memory(check, execute):
        # Shared buffers of 256 MiB: Windows must have all of it back when the process is gone. OpenExistingHeapFromFileMapping
        # kept every one until the computer restarted. The count is of the whole computer: a program that opens meanwhile moves
        # it by hundreds of MiB for a minute, so rounds go on until two are quiet. A leak shows in every round.
        shared = build_system_sample("NativeMetalSharedMemory", "metal_shared_memory.m", "-framework", "Foundation", "-framework", "Metal", "-fobjc-arc")
        left, correct = [], True
        for index in range(15):
            before = shared_commit()
            result_shared = execute(f"metal-shared-memory-{index}", shared, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
            time.sleep(0.7)
            left.append((shared_commit() - before) >> 20)
            correct &= result_shared.returncode == 0 and "PASS shared memory" in result_shared.stdout
            if not correct or sum(abs(each) < 64 for each in left) == 2:
                break
            time.sleep(index)
        check("metal-shared-buffers-leave-no-memory-behind", correct and sum(abs(each) < 64 for each in left) == 2,
              f"MiB left {left}\n" + result_shared.stdout[-600:] + result_shared.stderr[-600:])

    @suite.parallel
    def metal_surfaces(check, execute):
        metal_view = build_system_sample("NativeMetalView", "metal_view.m", *uikit, "-framework", "MetalKit")

        def refresh():
            with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
                result = execute("metal-view", scene_host, "--client-app", metal_view, "--dyld-cache", args.cache,
                                 "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                                 "--device-state", Path(directory) / "device", "--shim", shim, "--hidden-window",
                                 "--exec-timeout-ms", "20000", "--", "dev.ipaworkbench.native.nativemetalview")
            passed = result.returncode == 0 and re.search(r"MTKView automatic=\d+ paused=0 manual=1 resumed=\d+", result.stdout)
            slow = result.returncode == 1 and re.search(r"MTKView automatic callbacks=[1-4]\b", result.stderr)
            return passed or slow, passed, result.stdout + result.stderr[-500:]
        check.measure("mtkview-automatic-refresh-pause-manual-and-resume", refresh)

        scheduled = build_system_sample("NativeSurfaceScheduled", "surface_scheduled.m", *uikit, "-framework", "IOSurface")
        result = execute("surface-scheduled", scheduled, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        check("iosurface-lock-scheduled-metal-writer", result.returncode == 0 and
              "scheduled IOSurface avoid=e00002cc red=703 cpu=33" in result.stdout, result.stdout + result.stderr[-600:])
        # The order of two queues at one surface, and the count of its users in
        # the GPU that a pixel buffer pool looks at.
        for name, source, done in (("SurfaceCommitted", "surface_committed.m", "surface committed passed"),
                                   ("SurfaceGPUUse", "surface_gpu_use.m", "surface gpu use passed")):
            shared = build_system_sample("Native" + name, source, "-framework", "Foundation", "-framework", "Metal",
                                         "-framework", "IOSurface", "-lobjc", "-fobjc-arc")
            result = execute(source[:-2].replace("_", "-"), shared, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
            check("iosurface-" + source[8:-2].replace("_", "-"), result.returncode == 0 and done in result.stdout,
                  result.stdout + result.stderr[-600:])
        overwrite = build_system_sample("NativeSurfaceOverwrite", "surface_overwrite.m", "-framework", "Foundation",
                                        "-framework", "Metal", "-framework", "IOSurface", "-lobjc", "-fobjc-arc")
        result = execute("surface-overwrite", overwrite, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim,
                         "--", "check")
        check("iosurface-read-before-clear-partial-and-msaa-padding", result.returncode == 0 and
              "IOSurface read-before-clear, partial write, resolve and padding verified" in result.stdout,
              result.stdout + result.stderr[-800:])
        surface_layer = build_system_sample("NativeSurfaceLayer", "surface_layer.m", *uikit, "-framework", "IOSurface")
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            capture = Path(directory) / "surface.bmp"
            result = execute("surface-layer", scene_host, "--client-app", surface_layer, "--dyld-cache", args.cache,
                             "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                             "--device-state", Path(directory) / "device", "--shim", shim, "--hidden-window", "--mute-audio",
                             "--exec-timeout-ms", "20000", "--capture-frame", capture, "--capture-frame-count", "10",
                             "--", "dev.ipaworkbench.native.nativesurfacelayer")
            colors = []
            for i in range(1, 11):
                path = capture if i == 1 else capture.with_name(f"surface-{i}.bmp")
                if not path.exists():
                    break
                bmp = path.read_bytes()
                if len(bmp) < 54 or bmp[:2] != b"BM":
                    colors.append("invalid BMP")
                    break
                w, h = struct.unpack_from("<ii", bmp, 18)
                offsets = [54 + 4 * ((abs(h) * n // 4) * w + w * n // 4) for n in (1, 2, 3)]
                pixels = {bmp[pos:pos+4].hex() for pos in offsets}
                color = next(iter(pixels)) if len(pixels) == 1 else "mixed"
                if not colors or color != colors[-1]:
                    colors.append(color)
        # UIKit may commit the blue window before the first surface. Verify both
        # the GPU writes and the images presented by the window compositor.
        check("surface-float-dimensions-and-layer-contents", result.returncode == 0 and
              re.findall(r"surface 257x203 pitch \d+ pixel ([0-9a-f]+)", result.stdout) == ["ffff0000", "ff00ff00"] and
              colors in (["0000ffff", "00ff00ff"], ["ff0000ff", "0000ffff", "00ff00ff"]),
              {"colors": colors, "stdout": result.stdout, "stderr": result.stderr[-500:]})

    @suite.parallel
    def scene(check, execute):
        # build_release.py also uses this fixture after the suite exits.
        scene_app = build_system_sample("NativeSceneApp", "scene_app.m", "-framework", "UIKit", "-framework",
                                        "CoreGraphics", "-framework", "Foundation", "-lobjc", "-fobjc-arc",
                                        output_dir=ROOT / ".build/native-tests/signed")
        report = REPORTS / "native-dyld-scene-host.json"
        with tempfile.TemporaryDirectory() as directory:
            capture = Path(directory) / "scene.bmp"
            result = execute("scene-host", scene_host, "--client-app", scene_app, "--dyld-cache", args.cache,
                             "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                             "--device-state", Path(directory) / "device", "--shim", shim, "--report", report, "--capture-frame", capture,
                             "--capture-frame-count", "4", "--diag-env", "SCENE_WAIT_FOR_DISPLAY=1", "--", "dev.ipaworkbench.native.nativesceneapp")
            bitmaps = [path.read_bytes() for path in [capture, *(capture.with_name(f"scene-{i}.bmp") for i in (2, 3, 4))] if path.exists()]
        pair = json.loads(report.read_text(encoding="utf-8")) if report.exists() else {}
        out = pair.get("client", {}).get("stdout", "")
        frames = pair.get("client", {}).get("captured_frame_times", [])
        # Two commits in separate run loop passes may paint the same picture
        # again. The distinct pictures are red, then green.
        presented = len(bitmaps)
        bitmaps = [b for i, b in enumerate(bitmaps) if not i or b != bitmaps[i-1]]
        check("window-presents-red-then-green-on-layer-changes", result.returncode == 0 and
              len(bitmaps) == 2 and presented == len(frames) == pair["client"]["presented_frames"] <= 4 and
              all(b[:2] == b"BM" and struct.unpack_from("<ii", b, 18) == (1170, -2532) and
                  len(b) == 54 + 1170 * 2532 * 4 and b[54:58] == color and
                  b[54:].count(color) > 2_900_000
                  for b, color in zip(bitmaps, (bytes.fromhex("0000ffff"), bytes.fromhex("00ff00ff")))) and
              all(s["source"] == "CAMetalLayer" and s["present_us"] > 0 for s in frames) and  # WindowRenderer.m
              frames[1]["completed_us"] > frames[0]["completed_us"], frames)
        rendered = re.search(r"window rendered 390x844 red=(\d+) white=(\d+)", out)
        check("scene-host-launches-uikit-app-and-renders-window", result.returncode == 0 and
              pair.get("client", {}).get("exit_code") == 0 and not pair.get("client", {}).get("fault") and
              not pair.get("server", {}).get("fault") and
              "didFinishLaunching screen=390x844 scale=3\n" in out and
              "window scene=yes session=sceneID:dev.ipaworkbench.native.nativesceneapp-default\n" in out and
              "didBecomeActive state=0\n" in out and bool(rendered) and
              int(rendered[1]) > 300000 and int(rendered[2]) > 500, out + result.stderr[-1500:])
        with tempfile.TemporaryDirectory() as directory:
            variant = Path(directory) / scene_app.name
            shutil.copytree(scene_app, variant)
            info = plistlib.loads((variant / "Info.plist").read_bytes())
            info["UISupportedInterfaceOrientations"] = ["UIInterfaceOrientationLandscapeLeft"]
            for fmt in (plistlib.FMT_XML, plistlib.FMT_BINARY):
                (variant / "Info.plist").write_bytes(plistlib.dumps(info, fmt=fmt))
                capture = Path(directory) / (fmt.name + ".bmp")
                report = Path(directory) / (fmt.name + ".json")
                result = execute("scene-landscape-" + fmt.name, scene_host, "--client-app", variant,
                                 "--dyld-cache", args.cache, "--dyld-start", "--launchd-service",
                                 "com.apple.frontboard.systemappservices", "--device-state", Path(directory) / "device",
                                 "--shim", shim, "--capture-frame", capture, "--report", report,
                                 "--diag-env", "SCENE_WAIT_FOR_DISPLAY=1", "--", info["CFBundleIdentifier"])
                dimensions = struct.unpack_from("<ii", capture.read_bytes(), 18) if capture.exists() else ()
                client = json.loads(report.read_bytes()).get("client", {}) if report.exists() else {}
                check("landscape-only-scene-" + fmt.name, result.returncode == 0 and dimensions == (2532, -1170)
                      and "orientation=4" in result.stderr and "displayed ff0000\ndisplayed 00ff00" in result.stdout,
                      dict(dimensions=dimensions, code=result.returncode, presented=client.get("presented_frames"),
                           first_us=client.get("first_present_after_start_us"), out=result.stdout, tail=result.stderr[-600:]))
        # UIAlertController over a blue window: a black 20% dimming view, then
        # the alert platter, whose light material is a backdrop
        # (luminanceCurveMap, colorSaturate, colorBrightness, gaussianBlur) of
        # the dimmed blue with 13-point rounded corners. The blue is a software
        # window, then a full-screen Metal drawable below GPU planes.

    @suite.parallel
    def alerts(check, execute):
        alert_app = build_system_sample("NativeAlertApp", "alert_app.m", "-framework", "UIKit", "-framework", "QuartzCore",
                                        "-framework", "Metal", "-framework", "CoreGraphics", "-framework", "Foundation",
                                        "-lobjc", "-fobjc-arc")

        def frame_index(path: Path) -> int:
            return int(path.stem.rsplit("-", 1)[1]) if "-" in path.stem else 1
        native_alert = b""
        for mode, extra in (("software", ()), ("metal", ("--diag-env", "ALERT_METAL=1")),
                            ("metal-low", ("--diag-env", "ALERT_METAL=1", "--diag-env", "ALERT_SCALE=1")),
                            ("card", ("--diag-env", "ALERT_CARD=1"))):
            with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
                capture = Path(directory) / "alert.bmp"
                result = execute("alert-material-" + mode, scene_host, "--client-app", alert_app, "--dyld-cache", args.cache,
                                 "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                                 "--device-state", Path(directory) / "device", "--shim", shim, "--hidden-window", *extra,
                                 "--capture-frame", capture, "--capture-frame-count", "3", "--capture-frame-interval-ms", "500",
                                 "--exec-timeout-ms", "20000", "--", "dev.ipaworkbench.native.nativealertapp")
                frames = sorted(Path(directory).glob("alert*.bmp"), key=frame_index)
                picture = frames[-1].read_bytes() if frames else b""

            def alert_pixel(x: int, y: int) -> tuple[int, ...]:
                at = 54 + (y * 1170 + x) * 4
                return tuple(picture[at:at + 3]) if len(picture) >= at + 3 else ()

            def near(pixel: tuple[int, ...], bgr: tuple[int, int, int]) -> bool:
                return len(pixel) == 3 and all(abs(a - b) <= 4 for a, b in zip(pixel, bgr))
            samples = {"dimmed": alert_pixel(60, 300), "platter": alert_pixel(300, 1280), "corner": alert_pixel(183, 1103),
                       "button": alert_pixel(240, 1415)}
            # In the middle of the safe area (47 and 34 points): y 366.5, the last row of pixels is 1471.
            alert_passed = (result.returncode == 0 and
                  "alert presented 60,366 270x124" in result.stdout and picture[:2] == b"BM" and
                  struct.unpack_from("<ii", picture, 18) == (1170, -2532) and near(samples["dimmed"], (204, 0, 0)) and
                  near(samples["corner"], (204, 0, 0)) and near(samples["platter"], (255, 194, 194)) and
                  near(samples["button"], (255, 194, 194)))
            if not alert_passed:
                # The temporary directory is gone, but keep the exact bitmap
                # used by the assertion. Never overwrite an earlier failure.
                evidence = REPORTS / ("alert-material-failure-" + mode + "-" + uuid.uuid4().hex)
                evidence.mkdir()
                (evidence / "frame.bmp").write_bytes(picture)
                (evidence / "run.log").write_text(result.stdout + result.stderr, encoding="utf-8")
                (evidence / "check.json").write_text(json.dumps({
                    "exit_code": result.returncode, "samples": samples,
                    "command": result.args,
                }, indent=2), encoding="utf-8")
            check("alert-presents-dimming-and-light-platter-" + mode, alert_passed,
                  (samples, result.stdout[-400:], result.stderr[-600:]))
            if mode == "metal":
                native_alert = picture
            if mode == "metal-low":
                # Solid blue in both variants. Compare every pixel of the
                # rounded platter, including the title, message and button.
                def platter(image):
                    return b"".join(image[54+(y*1170+180)*4:54+(y*1170+990)*4] for y in range(1099,1472))
                reference, low = platter(native_alert), platter(picture)
                check("metal-low-resolution-base-retains-native-alert-text-and-mask",
                      alert_passed and len(reference) == 810*373*4 and low == reference,
                      {"native": hashlib.sha256(reference).hexdigest(), "low": hashlib.sha256(low).hexdigest()})
            if mode == "card":
                # A drawable that covers part of the window: the red card around
                # it, the green drawable clipped to the card with its rounded
                # corner, all under the dimming.
                card = {"red": alert_pixel(150, 150), "green": alert_pixel(540, 570), "inside": alert_pixel(150, 675),
                        "rounded": alert_pixel(123, 717)}
                check("partial-drawable-in-rounded-card", near(card["red"], (0, 0, 204)) and near(card["green"], (0, 204, 0)) and
                      near(card["inside"], (0, 204, 0)) and near(card["rounded"], (204, 0, 0)), card)
                # A half-transparent black bar whose blur effect view is below
                # its children: the blur mixes the red|green edge at x 585.
                bar = {"left": alert_pixel(300, 2400), "edge": alert_pixel(585, 2400), "right": alert_pixel(900, 2400)}
                check("backdrop-under-tinted-container", all(len(p) == 3 for p in bar.values()) and
                      bar["edge"][2] >= 20 and abs(bar["edge"][1] - bar["edge"][2]) <= 8 and
                      bar["left"][2] >= bar["left"][1] + 30 and bar["right"][1] >= bar["right"][2] + 20, bar)

    def playback(check, audio):
        for mode in ("native", "web", "controls"):
            label = mode + ("-pcm" if audio else "")
            name = f"{label}-http-avc-ranges-time-and-three-colors"
            if audio and not (RUNNER.parent / "DeviceTree.d84ap").is_file():
                check.skip(name, "no DeviceTree.d84ap beside runner")
                continue
            # Keep the numeric and pixel evidence. Release hundreds of MB of
            # raw test frames and the independent device after each run.

            def play():
                with tempfile.TemporaryDirectory(dir=REPORTS, ignore_cleanup_errors=True) as directory:
                    folder = Path(directory) / mode
                    result = subprocess.run([sys.executable, ROOT / "tests/verify_web_video.py", "--runner", RUNNER,
                                             "--cache", args.cache, "--shim", shim, "--scene-host", scene_host,
                                             "--mode", mode, "--out", folder,
                                             *(["--audio"] if audio else []),
                                             "--profile", "iphone_max" if audio or mode == "controls" else "iphone13"],
                                            cwd=ROOT, capture_output=True,
                                            encoding="utf-8", errors="replace")
                    for source in ("driver.log", "requests.json", "result.json", "playback/run.log",
                                   "playback/events.json", "playback/run.json", "playback/timing.csv"):
                        if (folder / source).is_file():
                            shutil.copyfile(folder / source, REPORTS / f"native-dyld-http-{label}-{Path(source).name}")
                    detail = (result.stdout + result.stderr)[-2200:]
                    if not audio:
                        return result.returncode == 0, True, detail
                    path = folder / "result.json"
                    if not path.is_file():
                        return False, False, detail
                    report = json.loads(path.read_bytes())
                    checks = report["checks"]
                    speaker = report["sound"]["speaker"]
                    # Only a delivery miss can be resampled. Every cycle, color,
                    # tone, HTTP range and silence during pause must still match.
                    delivery_only = (result.returncode == 1 and
                                     {k for k, ok in checks.items() if not ok} == {"delivery"} and
                                     speaker.get("host_played_frames", 0) > 0 and
                                     speaker.get("host_submitted_frames", 0) > 0 and
                                     "host_empty_queue_refills" in speaker and "host_dropped_frames" in speaker)
                    return result.returncode == 0 or delivery_only, result.returncode == 0, {
                        "checks": checks, "speaker": speaker, "tail": detail}
            if audio:
                check.measure(name, play)
            else:
                passed, _, detail = play()
                check(name, passed, detail)

    @suite.timed
    def http_audio(check, execute):
        # PCM delivery requires continuous playback with zero empty queue refills.
        playback(check, True)

    @suite.parallel
    def http_video(check, execute):
        playback(check, False)
        # Keep the standard 200 ms playback test above. Inspect every
        # presentation separately to catch a single mismatched layout. The
        # smallest screen keeps hundreds of pictures near 1 GB.
        # The second movie is decoded in another order than it is shown:
        # a player that shows pictures as they come returns to a past color.
        for label, name, extra in (("extent", "web-http-avc-full-width-through-layout-transitions", []),
                                   ("reordered", "web-http-avc-reordered-pictures-in-presentation-order", ["--reordered"])):
            with tempfile.TemporaryDirectory(dir=REPORTS, ignore_cleanup_errors=True) as directory:
                folder = Path(directory) / f"web-{label}"
                result = subprocess.run([sys.executable, ROOT / "tests/verify_web_video.py", "--runner", RUNNER,
                                         "--cache", args.cache, "--shim", shim, "--scene-host", scene_host,
                                         "--mode", "web", "--every-frame", *extra, "--out", folder,
                                         "--profile", "iphone_se"],
                                        cwd=ROOT, capture_output=True, text=True, encoding="utf-8", errors="replace")
                for source in ("driver.log", "requests.json", "result.json", "playback/run.log",
                               "playback/events.json", "playback/run.json", "playback/timing.csv"):
                    if (folder / source).is_file():
                        shutil.copyfile(folder / source, REPORTS / f"native-dyld-http-web-{label}-{Path(source).name}")
                check(name, result.returncode == 0, (result.stdout + result.stderr)[-2200:])

    @suite.parallel
    def video(check, execute):
        # AVPlayer decodes in the mediaplaybackd LaunchDaemon (VideoToolbox,
        # IOSurface pixel buffers, wired send rights, voucher originator for
        # foreground hardware). The HEVC-with-alpha banner of 21D61's
        # BluetoothUIService has partly transparent, partly lit pictures.
        video_app = build_system_sample("NativeVideoPlayer", "video_player.m", "-framework", "UIKit", "-framework",
                                        "QuartzCore", "-framework", "Metal", "-framework", "AVFoundation", "-framework",
                                        "CoreVideo", "-framework", "CoreMedia", "-framework", "Foundation", "-lobjc",
                                        "-fobjc-arc")
        movie = "/System/Library/CoreServices/BluetoothUIService.app/Banner-PID-8201-mov/Banner-PID-8201-Loop.mov"
        from verify_video_overlay import inspect_overlay
        overlay_video = build_system_sample("NativeVideoOverlay", "video_overlay.m", "-framework", "UIKit",
                                            "-framework", "QuartzCore", "-framework", "Metal", "-framework",
                                            "Foundation", "-framework", "AVFoundation", "-framework", "CoreMedia",
                                            "-lobjc", "-fobjc-arc")
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            result = execute("video-overlay", scene_host, "--client-app", overlay_video, "--dyld-cache", args.cache,
                             "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                             "--device-state", Path(directory) / "device", "--shim", shim, "--hidden-window",
                             "--capture-frame", Path(directory) / "frame.bmp", "--capture-frame-count", "30",
                             "--capture-frame-interval-ms", "180", "--mute-audio", "--diag-env", "VIDEO_PATH=" + movie,
                             "--diag-env", "IPA_TRACE_RENDER_SLOTS=1", "--exec-timeout-ms", "30000",
                             "--", "dev.ipaworkbench.native.nativevideooverlay")
            ok, evidence = inspect_overlay(Path(directory), result.stdout + result.stderr)
        check("avplayer-metal-overlay-advances-and-retires", result.returncode == 0 and ok,
              (evidence, result.stdout[-300:], result.stderr[-400:]))
        # Ten bit HEVC, plain and HDR: the window must stay with the GPU and keep the movie's rate.
        from verify_deep_video import run_deep_videos
        for name, ok, evidence in run_deep_videos(execute, scene_host, args.cache, shim):
            check("avplayer-ten-bit-hevc-" + name, ok, evidence)
        def play_movie(mode):
            with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
                result = execute("video-player-" + mode, scene_host, "--client-app", video_app, "--dyld-cache", args.cache,
                                 "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                                 "--device-state", Path(directory) / "device", "--shim", shim, "--hidden-window",
                                 "--capture-frame", Path(directory) / "frame.bmp",
                                 "--mute-audio", "--diag-env", "VIDEO_PATH=" + movie, "--diag-env", "VIDEO_MODE=" + mode,
                                 "--exec-timeout-ms", "30000", "--", "dev.ipaworkbench.native.nativevideoplayer",
                                 timing=mode == "output")
                # The runner writes the last presented frame as frame-<index>.bmp.
                finals = sorted(Path(directory).glob("frame-*.bmp"), key=lambda p: int(p.stem.split("-")[1]))
                last = finals[-1].read_bytes() if finals else b""
            played = re.search(r"presentation 168x168 time ([0-9.]+) rate 1\.0", result.stdout)
            playing = (result.returncode == 0 and "item status 1 error none 0" in result.stdout and
                       played is not None and float(played.group(1)) > 0.5)
            return result, playing, last

        def decoded():
            result, playing, _ = play_movie("output")
            frames = re.search(r"^frames (\d+)$", result.stdout, re.M)
            # video_player.m logs exactly pictures 1 and 60. Below 60 a
            # missing second picture is a rate miss, not a corrupt image.
            lit = re.findall(r"^frame (\d+) mean .* lit (\d+)%$", result.stdout, re.M)
            count = int(frames[1]) if frames else 0
            valid = (playing and count > 0 and "buffer 168x168 format BGRA iosurface 1" in result.stdout and
                     "metal texture 0 168x168 format 80" in result.stdout and
                     [int(i) for i, _ in lit] == ([1, 60] if count >= 60 else [1]) and all(int(v) > 5 for _, v in lit))
            return valid, count >= 60, (result.stdout[-600:], result.stderr[-800:])
        check.measure("avplayer-video-output-decodes-pictures", decoded)

        result, playing, last = play_movie("layer")
        # FigVideoLayer shows a CAImageQueue slot of mediaplaybackd's
        # context; the app compositor maps the queue and draws the image
        # due at the media time. Aspect fit puts the square movie at
        # y 681..1851 of the 1170x2532 grey window.
        inside = outside = covered = 0
        if last[:2] == b"BM" and struct.unpack_from("<ii", last, 18) == (1170, -2532):
            for y in range(0, 2532, 6):
                for x in range(0, 1170, 6):
                    at = 54 + (y * 1170 + x) * 4
                    changed = tuple(last[at:at + 3]) != (64, 64, 64)
                    if 690 <= y <= 1842:
                        covered += 1
                        inside += changed
                    elif y < 670 or y > 1862:
                        outside += changed
        check("avplayer-layer-plays-in-mediaplaybackd", playing and covered and inside > covered * 0.15 and
              outside == 0, (inside, covered, outside, result.stdout[-600:], result.stderr[-800:]))

    @suite.parallel
    def app_services(check, execute):
        # The services games query while starting. Each step must be reached
        # and answered or awaited without a stop; gamed, the haptic server and
        # StoreKit run as LaunchDaemons. Missing callbacks are printed only.
        services_app = build_system_sample("NativeGameServices", "game_services.m", "-framework", "UIKit", "-framework",
                                           "Foundation", "-framework", "AVFoundation", "-framework",
                                           "AppTrackingTransparency", "-framework", "CoreHaptics", "-framework",
                                           "CoreLocation", "-framework", "CoreMotion", "-framework", "GameController",
                                           "-framework", "GameKit", "-framework", "Photos", "-framework", "StoreKit",
                                           "-framework", "UserNotifications", "-lobjc", "-fobjc-arc")
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            result = execute("game-services", scene_host, "--client-app", services_app, "--dyld-cache", args.cache,
                             "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                             "--device-state", Path(directory) / "device", "--shim", shim, "--hidden-window",
                             "--mute-audio", "--exec-timeout-ms", "90000", "--", "dev.ipaworkbench.native.nativegameservices")
        steps = re.findall(r"^step (\w+)$", result.stdout, re.M)
        check("game-services-reached-without-stops", result.returncode == 0 and "game services finished" in result.stdout and
              steps == ["controllers", "haptics", "motion", "storekit", "gamekit", "photos", "location", "notifications",
                        "tracking", "audio", "device", "icloud"] and "audio category 1 active 1" in result.stdout,
              (result.stdout[-1200:], result.stderr[-800:]))
        # What apps and their analytics, payment and sharing SDKs ask while they
        # start: pasteboard, URL schemes, telephony, reachability, identifiers,
        # DeviceCheck, biometrics, capture/contacts/calendar/speech permission,
        # NaturalLanguage, Vision, input modes, now playing, locale. pasted
        # accepts the write (change count 1); it knows who may read it back by
        # the team of the signature, which this App has none of (pasteboard.m does).
        app_services = build_system_sample("NativeAppServices", "app_services.m", *[
            arg for framework in ("UIKit", "Foundation", "CoreGraphics", "AVFoundation", "AdSupport", "Contacts",
                                  "CoreTelephony", "DeviceCheck", "EventKit", "LocalAuthentication", "MediaPlayer",
                                  "NaturalLanguage", "Speech", "SystemConfiguration", "Vision")
            for arg in ("-framework", framework)], "-lobjc", "-fobjc-arc")
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            result = execute("app-services", scene_host, "--client-app", app_services, "--dyld-cache", args.cache,
                             "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                             "--device-state", Path(directory) / "device", "--shim", shim, "--hidden-window",
                             "--mute-audio", "--exec-timeout-ms", "90000", "--", "dev.ipaworkbench.native.nativeappservices")
        steps = re.findall(r"^step (.+)$", result.stdout, re.M)
        check("app-services-reached-without-stops", result.returncode == 0 and "app services finished" in result.stdout and
              steps == ["pasteboard", "url schemes", "telephony", "reachability", "advertising", "devicecheck",
                        "biometrics", "capture", "contacts", "calendars", "speech", "language", "vision", "keyboards",
                        "now playing", "locale"] and "pasteboard change after write 1" in result.stdout and
              "advertising identifier zero 1" in result.stdout and
              "attribution token 0 error 2 at once 1" in result.stdout and
              "language zh-Hans" in result.stdout and "vision rectangles 1 count 1" in result.stdout,
              (result.stdout[-1200:], result.stderr[-800:]))
        # Services apps reach from a button: speech, recording, the audio input,
        # ARKit, PDF, the share sheet, Safari, the image picker, Sign in with
        # Apple, ReplayKit and feedback. Known answers here: no microphone, no
        # ARKit or camera. The sheet and the page in use: verify_share_sheet.py,
        # verify_web_pages.py.
        media = build_system_sample("NativeMediaServices", "media_services.m", *[
            arg for framework in ("UIKit", "Foundation", "CoreGraphics", "ARKit", "AVFoundation", "AudioToolbox",
                                  "AuthenticationServices", "PDFKit", "ReplayKit", "SafariServices")
            for arg in ("-framework", framework)], "-lobjc", "-fobjc-arc")
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            result = execute("media-services", scene_host, "--client-app", media, "--dyld-cache", args.cache,
                             "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                             "--device-state", Path(directory) / "device", "--shim", shim, "--hidden-window",
                             "--mute-audio", "--exec-timeout-ms", "150000", "--", "dev.ipaworkbench.native.nativemediaservices")
        steps = re.findall(r"^step (.+)$", result.stdout, re.M)
        check("media-services-reached-without-stops", result.returncode == 0 and "media services finished" in result.stdout and
              steps == ["speech", "recorder", "audio engine input", "arkit", "pdf", "share sheet", "safari view",
                        "image picker", "apple id button", "replaykit", "feedback"] and
              "pdf bytes 1 pages 1 text 1 thumbnail red 1" in result.stdout and
              "share sheet presented 1 dismissed 1" in result.stdout and "speech started 1 finished 1" in result.stdout and
              "safari view presented 1 dismissed 1" in result.stdout and "apple id button 1" in result.stdout and
              "feedback done system sound completed 1" in result.stdout,
              (result.stdout[-1200:], result.stderr[-800:]))
        # What a button of an App may ask of the system, answered in time: the store without an account, notifications
        # that were not allowed, previews, mail, print, Wi-Fi, VPN, sensors, the passcode, Game Center.

    @suite.parallel
    def answers(check, execute):
        answers_app = build_system_sample("NativeServiceAnswers", "service_answers.m", *[
            arg for framework in ("UIKit", "Foundation", "CoreGraphics", "AVFoundation", "BackgroundTasks", "CoreHaptics",
                                  "CoreMotion", "CoreSpotlight", "GameKit", "Security", "LocalAuthentication", "MessageUI",
                                  "NetworkExtension", "QuickLook", "StoreKit", "SystemConfiguration", "UserNotifications")
            for arg in ("-framework", framework)], "-lobjc", "-fobjc-arc", "-Wno-deprecated-declarations")
        info = answers_app / "Info.plist"
        info.write_bytes(plistlib.dumps(plistlib.loads(info.read_bytes()) | {
            "NSFaceIDUsageDescription": "sample", "NSMotionUsageDescription": "sample",
            "BGTaskSchedulerPermittedIdentifiers": ["sample.refresh"], "UIBackgroundModes": ["fetch"],
            "NSAppTransportSecurity": {"NSAllowsArbitraryLoads": True}}))
        entitle(answers_app, "dev.ipaworkbench.native.nativeserviceanswers",
                {"com.apple.developer.networking.wifi-info": True, "com.apple.developer.game-center": True})
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            result = execute("service-answers", scene_host, "--client-app", answers_app, "--dyld-cache", args.cache,
                             "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                             "--device-state", Path(directory) / "device", "--shim", shim, "--hidden-window",
                             "--mute-audio", "--diag-env", "STEPS=" + SERVICE_STEPS, "--exec-timeout-ms", "150000",
                             "--", "dev.ipaworkbench.native.nativeserviceanswers")
        missing = [line for line in SERVICE_ANSWERS if not re.search("^" + line, result.stdout, re.M)]
        check("services-of-the-system-answer", result.returncode == 0 and "answers finished" in result.stdout and not missing,
              (missing, result.stdout[-1500:], result.stderr[-800:]))
        # The containers of App groups: SceneHost's containermanagerd gives them to an App by its signature, the same ones at the
        # next launch. Settings of a group that a device had before there were containers are kept.
        groups_app = build_system_sample("NativeAppGroups", "app_groups.m", "-framework", "UIKit", "-framework", "Foundation",
                                         "-framework", "CoreGraphics", "-fobjc-arc")
        entitle(groups_app, "dev.ipaworkbench.native.nativeappgroups", {"com.apple.security.application-groups": [
            "group.dev.ipaworkbench.sample.first", "group.dev.ipaworkbench.sample.second"]})
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            launches = [execute("app-groups-" + str(n), scene_host, "--client-app", groups_app, "--dyld-cache", args.cache,
                                "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                                "--device-state", Path(directory) / "device", "--shim", shim, "--hidden-window", "--mute-audio",
                                *(("--diag-env", "OLD_SETTINGS=1") if n == 1 else ()), "--exec-timeout-ms", "30000", "--",
                                "dev.ipaworkbench.native.nativeappgroups") for n in (1, 2)]
            # The App and its cfprefsd ask for a group at the same time. Each group has one container, whoever came first.
            volume, = Path(directory).glob("device/volumes/*/volume.sqlite3")
            with contextlib.closing(sqlite3.connect(volume)) as database:
                containers, = database.execute("SELECT count(*) FROM nodes WHERE path LIKE '%/Shared/AppGroup/%/.com.apple."
                                               "mobile_container_manager.metadata.plist'").fetchone()
        always = ["container: 1 1", "place: 1", "asked again: 1", "different groups: 1", "group of others: (null)",
                  "directory: 40755 501", "caches: 40755 501", "write: 1 (null)", "settings: shared", "settings of the App: (null)",
                  "settings in the group: 100600 501", "settings in the App: none", "coordinated write: 1 (null)",
                  "coordinated read: coordinated (null)", "presenter told: 1", "app groups finished"]
        wanted = [always + ["old settings written: 1", "old settings: old", "old settings changed: new", "old file: old",
                            "directory of the last launch: none", "file of the last launch: (null)", "settings of the last launch: (null)"],
                  always + ["directory of the last launch: same", "file of the last launch: kept", "settings of the last launch: shared"]]
        missing = [[line for line in lines if line not in r.stdout.splitlines()] for lines, r in zip(wanted, launches)]
        check("app-groups-have-containers-and-keep-old-settings",
              all(r.returncode == 0 for r in launches) and not any(missing) and containers == 2,
              (missing, containers, [(r.stdout[-900:], r.stderr[-400:]) for r in launches]))
        # Nobody is signed in to Game Center: the App gets its answer, and the page with leaderboards goes away again.
        game_app = build_system_sample("NativeGameCenterPage", "game_center_page.m", "-framework", "UIKit", "-framework", "Foundation",
                                       "-framework", "CoreGraphics", "-framework", "GameKit", "-fobjc-arc")
        entitle(game_app, "dev.ipaworkbench.native.nativegamecenterpage", {"com.apple.developer.game-center": True})
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            result = execute("game-center-page", scene_host, "--client-app", game_app, "--dyld-cache", args.cache, "--dyld-start",
                             "--launchd-service", "com.apple.frontboard.systemappservices", "--device-state", Path(directory) / "device",
                             "--shim", shim, "--hidden-window", "--mute-audio", "--exec-timeout-ms", "60000", "--",
                             "dev.ipaworkbench.native.nativegamecenterpage")
        check("game-center-answers-and-its-page-closes", result.returncode == 0 and all(line in result.stdout.splitlines() for line in (
            "player: controller 0, signed in 0, GKErrorDomain 6", "leaderboards animated 1: finished 1, left over 0",
            "leaderboards animated 0: finished 1, left over 0", "game center page finished")),
              (result.stdout[-800:], result.stderr[-400:]))
        # Two launches with one device state: files in Documents and Caches and
        # a keychain item written by the first are read by the second.
        # NSUserDefaults goes through cfprefsd (root; it reads the device's
        # /etc/master.passwd), which writes the value when the session stops:
        # launchd sends SIGTERM and libxpc waits for its open transactions.

    @suite.parallel
    def persistence(check, execute):
        persistence = build_system_sample("NativeAppPersistence", "app_persistence.m", "-framework", "UIKit",
                                          "-framework", "Foundation", "-framework", "Security", "-lobjc", "-fobjc-arc")
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            launches = [execute("app-persistence-" + str(n), scene_host, "--client-app", persistence, "--dyld-cache",
                                args.cache, "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                                "--device-state", Path(directory) / "device", "--shim", shim, "--hidden-window",
                                "--exec-timeout-ms", "30000", "--", "dev.ipaworkbench.native.nativeapppersistence")
                        for n in (1, 2)]
        reads = [re.search(r"^read defaults (\d+) documents (\d+) caches (\d+) keychain (\d+)$", r.stdout, re.M)
                 for r in launches]
        check("app-files-and-keychain-persist-across-launches",
              all(r.returncode == 0 and "keychain write status 0" in r.stdout for r in launches) and
              all(reads) and reads[0].groups() == ("0", "0", "0", "0") and reads[1].groups() == ("1", "1", "1", "1"),
              [(r.stdout[-500:], r.stderr[-400:]) for r in launches])
        if sys.platform == "win32":
            from verify_device_paths import extended
            # Keep cleanup inside the temporary tree, using extended paths.
            # Pass an ordinary absolute path to the runner being tested.
            scratch = REPORTS.resolve()
            with tempfile.TemporaryDirectory(dir=extended(scratch)) as temp:
                paths = scratch / Path(temp).name / "device-paths"
                result = subprocess.run([sys.executable, ROOT / "tests/verify_device_paths.py",
                                         "--runner", RUNNER, "--cache", args.cache, "--shim", shim,
                                         "--scene-host", scene_host, "--out", paths], cwd=ROOT,
                                        capture_output=True, text=True, encoding="utf8", errors="replace", timeout=240)
                outcome = paths / "results.json"
                if outcome.exists():
                    shutil.copyfile(outcome, REPORTS / "native-dyld-device-paths.json")
                check("long-device-state-sparse-file-backup-keychain-and-isolation",
                      result.returncode == 0 and "PASS long device paths" in result.stdout,
                      result.stdout + result.stderr[-1600:])
        from settings import DisplaySettings, PROFILES, save_settings
        clients = build_system_sample("NativeScreenClients", "display_probe.m", "-DPROBE_SCREEN_CLIENTS",
                                      "-framework", "Foundation", "-framework", "UIKit", "-framework", "QuartzCore", "-lobjc")
        screen = build_system_sample("NativeScreen", "display_probe.m", "-DPROBE_SCREEN", "-framework", "UIKit", "-lobjc")
        backboard = build_system_sample("NativeBackBoardDisplay", "backboard_display.c", "-F",
                                        str(SDK / "System/Library/PrivateFrameworks"), "-framework",
                                        "BackBoardServices", "-framework", "GraphicsServices")
        with tempfile.TemporaryDirectory(dir=APP.parent) as directory:
            for profile in (DisplaySettings(profile="iphone13"),
                            DisplaySettings(profile="ipad", orientation="landscape", refresh_hz=120)):
                save_settings(directory, profile)
                label = "cadisplay-" + profile.profile
                result = execute(label, clients, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim,
                                 "--display-settings", Path(directory) / "settings.json")
                scale = profile.pixel_scale
                width, height = (n * scale for n in profile.size)
                result_bks = execute("backboard-" + profile.profile, backboard, "--dyld-cache", args.cache,
                                     "--dyld-start", "--display-settings", Path(directory) / "settings.json")
                w, h = profile.size
                expected_bks = f"GraphicsServices points {w}x{h} pixels {width}x{height}"
                check("backboard-mig-display-" + profile.profile, result_bks.returncode == 0 and
                      expected_bks in result_bks.stdout, result_bks.stdout + result_bks.stderr[-400:])
                uid = uuid.uuid5(uuid.NAMESPACE_DNS, f"display.{profile.profile}.ipaworkbench.local")
                expected = (f"class CADisplay shared=1 id=1 name=LCD device={PROFILES[profile.profile][0]} uuid={uid}\n"
                            f"bounds {width}x{height} pointScale={scale} mode {width}x{height} scale={scale} "
                            f"Hz={profile.refresh_hz} modes=1 selected=1")
                check(label, result.returncode == 0 and "CADisplay.displays count=1\n" in result.stdout
                      and expected in result.stdout and "UISDisplayContext.defaultContext present=1" in result.stdout,
                      result.stdout + result.stderr[-400:])
                result = execute("uiscreen-" + profile.profile, screen, "--dyld-cache", args.cache, "--dyld-start",
                                 "--shim", shim, "--display-settings", Path(directory) / "settings.json")
                w, h = profile.size
                expected = (f"screen {w}x{h} scale {scale:.2f} native {width}x{height} scale {scale:.2f}\n"
                            f"max Hz {profile.refresh_hz}\n")
                check("real-uiscreen-" + profile.profile, result.returncode == 0 and expected in result.stdout,
                      result.stdout + result.stderr[-400:])


def platform(check, execute, args, tree_settings):
    processors = build_system_sample("NativeProcessorInfo", "processor_info.c")
    result = execute("processor-info", processors, "--dyld-cache", args.cache, "--dyld-start")
    check("processor-topology-and-advancing-load", result.returncode == 0 and
          "processor topology and load verified" in result.stdout, result.stdout + result.stderr[-500:])
    resources = args.cache.parent / "root/private/preboot/Cryptexes/OS/System/Library/PrivateFrameworks/WebCore.framework"
    has_localizations = (resources / "Info.plist").is_file()
    has_cryptex_links = (args.cache.parent / "cryptex-symlinks.tsv").is_file()
    if has_localizations or has_cryptex_links:
        localization = build_system_sample("NativeFrameworkLocales", "framework_localizations.m",
                                           "-framework", "Foundation", "-framework", "CoreFoundation", "-fobjc-arc")
    if has_localizations:
        if sys.platform == "win32":
            from verify_host_paths import verify as verify_paths
            verify_paths(execute, check, args.cache, localization, APP.parent)
        result = execute("framework-locales", localization, "--dyld-cache", args.cache, "--dyld-start")
        check("cryptex-framework-lookup-and-localizations", result.returncode == 0 and
              "English and French resources verified" in result.stdout, result.stdout + result.stderr[-500:])
    else:
        check.skip("cryptex-framework-lookup-and-localizations", "WebCore cryptex resources absent")
    if has_cryptex_links:
        result = execute("cryptex-library", localization, "--dyld-cache", args.cache, "--dyld-start",
                         "--", "cryptex-library")
        check("cryptex-relative-library-link-and-dlopen", result.returncode == 0 and
              "O_NOFOLLOW and system library dlopen verified" in result.stdout,
              result.stdout + result.stderr[-500:])
    else:
        check.skip("cryptex-relative-library-link-and-dlopen", "Cryptex symlink manifest absent")
    mmap_hint = build_system_sample("NativeMmapHint", "mmap_hint.c")
    with tempfile.TemporaryDirectory() as device:
        result = execute("mmap-hint", mmap_hint, "--dyld-cache", args.cache, "--dyld-start",
                         "--device-state", device)
    check("mmap-nonfixed-hint-retry-and-fixed-mach-boundaries", result.returncode == 0 and
          "anonymous/private/shared retry, fixed errors, no-space and Mach unchanged verified" in result.stdout,
          result.stdout + result.stderr[-800:])
    tcp = build_system_sample("NativeOfflineTCP", "offline_tcp.c")
    result = execute("offline-tcp", tcp, "--dyld-cache", args.cache, "--dyld-start")
    check("offline-tcp-descriptors-options-and-connect", result.returncode == 0 and
          "unbound address and offline errors verified" in result.stdout, result.stdout + result.stderr[-500:])
    control_info = build_system_sample("NativeProcFdSocketinfoControl", "proc_fd_socketinfo_control.c")
    result = execute("proc-fd-socketinfo-control", control_info, "--dyld-cache", args.cache,
                     "--dyld-start", "--network", "--exec-timeout-ms", "15000")
    check("proc-pidfd-socketinfo-control-identity-queue-and-knote", result.returncode == 0 and
          "kernel control socketinfo verified: 792 bytes" in result.stdout, result.stdout + result.stderr[-600:])
    tcp_info = build_system_sample("NativeProcFdSocketinfoTcp", "proc_fd_socketinfo_tcp.c")
    result = execute("proc-fd-socketinfo-tcp-offline", tcp_info, "--dyld-cache", args.cache,
                     "--dyld-start", "--exec-timeout-ms", "15000")
    check("proc-pidfd-socketinfo-tcp-unconnected-ipv4-ipv6", result.returncode == 0 and
          "TCP socketinfo verified" in result.stdout, result.stdout + result.stderr[-600:])
    result = execute("proc-fd-socketinfo-tcp", tcp_info, "--dyld-cache", args.cache, "--dyld-start",
                     "--network", "--exec-timeout-ms", "15000", "--", "network")
    check("proc-pidfd-socketinfo-tcp-listen-connect-buffers-knotes-half-close", result.returncode == 0 and
          "TCP socketinfo verified with a loopback connection" in result.stdout, result.stdout + result.stderr[-600:])
    udp_info = build_system_sample("NativeProcFdSocketinfoUdp", "proc_fd_socketinfo_udp.c")
    result = execute("proc-fd-socketinfo-udp-offline", udp_info, "--dyld-cache", args.cache,
                     "--dyld-start", "--exec-timeout-ms", "15000")
    check("proc-pidfd-socketinfo-udp-unbound-ipv4-ipv6-v6only-sndbuf", result.returncode == 0 and
          "UDP socketinfo verified" in result.stdout, result.stdout + result.stderr[-600:])
    result = execute("proc-fd-socketinfo-udp", udp_info, "--dyld-cache", args.cache, "--dyld-start",
                     "--network", "--exec-timeout-ms", "15000", "--", "network")
    check("proc-pidfd-socketinfo-udp-bind-connect-sendto-queue-mapped", result.returncode == 0 and
          "UDP socketinfo verified with loopback traffic" in result.stdout, result.stdout + result.stderr[-600:])
    local_info = build_system_sample("NativeProcFdSocketinfoLocal", "proc_fd_socketinfo_local.c")
    result = execute("proc-fd-socketinfo-local-offline", local_info, "--dyld-cache", args.cache,
                     "--dyld-start", "--exec-timeout-ms", "15000")
    check("proc-pidfd-socketinfo-local-pairs-queue-shutdown-detach", result.returncode == 0 and
          "local socketinfo verified" in result.stdout, result.stdout + result.stderr[-600:])
    result = execute("proc-fd-socketinfo-local", local_info, "--dyld-cache", args.cache, "--dyld-start",
                     "--network", "--exec-timeout-ms", "15000", "--", "network")
    check("proc-pidfd-socketinfo-local-mdnsresponder-peer-address", result.returncode == 0 and
          "local socketinfo verified with mDNSResponder" in result.stdout, result.stdout + result.stderr[-600:])
    # IOService:/ is the IOPlatformExpertDevice; IOPlatformUUID follows the
    # virtual UDID (generatePlatformUUID over its ECID and CPID).
    platform_root = build_system_sample(
        "NativeIOKitPlatformRoot", "iokit_platform_root.c",
        str(SDK / "System/Library/Frameworks/IOKit.framework/Versions/A/IOKit.tbd"), "-framework", "CoreFoundation")
    with tempfile.TemporaryDirectory(prefix="ipa-platform-root-") as directory:
        result = execute("iokit-platform-root", platform_root, "--dyld-cache", args.cache, "--dyld-start",
                         "--device-state", directory, no_device_tree=True)
        expected = ""
        database = Path(directory) / "device-identity.sqlite3"
        if database.is_file():
            import sqlite3
            with contextlib.closing(sqlite3.connect(database)) as connection:
                udid = connection.execute("SELECT udid FROM identity").fetchone()[0]
            space = bytes.fromhex("A6DD4CCBB5E84AF5ACDDB6DC6A0542B8")
            digest = bytearray(hashlib.sha1(space + int(udid[9:], 16).to_bytes(8, "little") +
                                            int(udid[:8], 16).to_bytes(4, "little")).digest()[:16])
            digest[6] = (digest[6] & 0x0F) | 0x50
            digest[8] = (digest[8] & 0x3F) | 0x80
            text = digest.hex().upper()
            expected = f"{text[:8]}-{text[8:12]}-{text[12:16]}-{text[16:20]}-{text[20:]}"
    check("iokit-service-root-platform-uuid-from-virtual-ecid", result.returncode == 0 and bool(expected) and
          f"IOService:/ D84AP IOPlatformUUID {expected}" in result.stdout, result.stdout + result.stderr[-600:])
    if args.device_tree.is_file():
        with tempfile.TemporaryDirectory(prefix="ipa-platform-chosen-") as directory:
            result = execute("iokit-platform-chosen", platform_root, "--dyld-cache", args.cache, "--dyld-start",
                             "--display-settings", tree_settings, "--device-tree", args.device_tree,
                             "--device-state", directory, "--", "tree")
        check("iokit-device-tree-child-is-plain-ioservice",
              result.returncode == 0 and "IODeviceTree:/chosen IOService class verified" in result.stdout,
              result.stdout + result.stderr[-600:])
    # 21D61 AppleMobileFileIntegrity's security.mac.amfi leaves: Developer
    # Mode off, resolved, trust cache interface 3; read-only.
    amfi = build_system_sample("NativeAmfiSysctl", "amfi_sysctl.c")
    result = execute("amfi-sysctl", amfi, "--dyld-cache", args.cache, "--dyld-start")
    check("amfi-developer-mode-sysctls-read-only", result.returncode == 0 and
          "AMFI sysctls verified" in result.stdout, result.stdout + result.stderr[-600:])


def network(check, execute, args):
    attribution = build_system_sample("NativeSocketAttribution", "socket_attribution.c")
    for mode, extra, expected in (("offline", ("--", "offline"), "offline"),
                                  ("online", ("--network",), "loopback and accept")):
        result = execute("socket-attribution-" + mode, attribution, "--dyld-cache", args.cache,
                         "--dyld-start", "--exec-timeout-ms", "15000", *extra)
        check("socket-attribution-uuid-persona-and-permissions-" + mode, result.returncode == 0 and
              f"socket attribution {expected} verified" in result.stdout, result.stdout + result.stderr[-600:])
    tcp_buffers = build_system_sample("NativeTcpSockbuf", "tcp_sockbuf.c")
    for mode, flags in (("offline", ()), ("online", ("--network",))):
        for case in ("ipv4", "ipv6", "resize", "limits", *(("accept",) if flags else ())):
            result = execute("tcp-buffer-" + mode + "-" + case, tcp_buffers, "--dyld-cache", args.cache,
                             "--dyld-start", "--exec-timeout-ms", "15000", *flags, "--", case)
            check("tcp-buffer-" + mode + "-" + case, result.returncode == 0 and
                  "TCP buffer mismatches=0" in result.stdout, result.stdout + result.stderr[-600:])
    tcp_lowat = build_system_sample("NativeTcpReceiveLowat", "tcp_receive_lowat.c")
    result = execute("tcp-receive-lowat", tcp_lowat, "--dyld-cache", args.cache, "--dyld-start",
                     "--network", "--exec-timeout-ms", "15000")
    check("tcp-receive-low-water-poll-kevent-and-read", result.returncode == 0 and
          "TCP receive low water, poll, kevent, short reads, peek, timeout and EOF verified" in result.stdout,
          result.stdout + result.stderr[-600:])
    tcp_watch = build_system_sample("NativeTcpReadWatch", "tcp_read_watch.c", "-lpthread")

    def watch():
        result = execute("tcp-read-watch", tcp_watch, "--dyld-cache", args.cache, "--dyld-start",
                         "--network", "--exec-timeout-ms", "15000")
        passed = (result.returncode == 0 and
                  "TCP watch listener, alias thresholds, wake, resize, dup2=128 and close verified" in result.stdout)
        slow = (result.returncode == 1 and "tcp watch line=" in result.stderr and
                "clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - start < 2500000000ULL" in result.stderr)
        return passed or slow, passed, result.stdout + result.stderr[-600:]
    check.measure("tcp-read-watch-live-thresholds-and-fd-replacement", watch)

    socket_watch = build_system_sample("NativeSocketWatch", "socket_watch.c")
    result = execute("socket-watch", socket_watch, "--dyld-cache", args.cache, "--dyld-start",
                     "--network", "--exec-timeout-ms", "15000")
    check("local-and-udp-knote-replacement-empty-record-and-watermark", result.returncode == 0 and
          "local stream and datagram, UDP zero, low water and 256 replacements verified" in result.stdout,
          result.stdout + result.stderr[-600:])
    socket_status = build_system_sample("NativeSocketStatus", "socket_status.c")
    result = execute("socket-status", socket_status, "--dyld-cache", args.cache, "--dyld-start",
                     "--network", "--exec-timeout-ms", "15000")
    check("socket-status-retouch-replacement-and-half-close", result.returncode == 0 and
          "socket status connect, retouch, 128 replacements and half-close verified" in result.stdout,
          result.stdout + result.stderr[-600:])
    tcp_stream = build_system_sample("NativeTcpReceiveStream", "tcp_receive_stream.c", "-lpthread")
    result = execute("tcp-receive-stream", tcp_stream, "--dyld-cache", args.cache, "--dyld-start",
                     "--network", "--exec-timeout-ms", "15000")
    check("tcp-receive-stream-shrink-and-low-water-wake", result.returncode == 0 and
          "TCP receive queue preserved 1048576 ordered bytes, shrink and low-water wake verified" in result.stdout,
          result.stdout + result.stderr[-600:])
    aio = build_system_sample("NativeAioFile", "aio_file.c")
    result = execute("aio-file", aio, "--dyld-cache", args.cache, "--dyld-start", "--exec-timeout-ms", "15000")
    check("aio-vnode-offset-append-suspend-limits-and-close", result.returncode == 0 and
          "aio positional, append, suspend, return, fsync, limits, close and vnode verified" in result.stdout,
          result.stdout + result.stderr[-600:])
    listener = build_system_sample("NativeSocketListen", "socket_listen.c")
    result = execute("socket-listen", listener, "--dyld-cache", args.cache, "--dyld-start", "--network",
                     "--exec-timeout-ms", "15000")
    check("tcp-listen-and-accept-loopback", result.returncode == 0 and "TCP listen/accept: IPv4" in result.stdout,
          result.stdout + result.stderr[-600:])
    reuse = build_system_sample("NativeSocketReuse", "socket_reuse.c")
    result = execute("socket-reuse", reuse, "--dyld-cache", args.cache, "--dyld-start", "--network",
                     "--exec-timeout-ms", "10000")
    check("reuse-port-option-dup-single-binding-and-real-datagram", result.returncode == 0 and
          "UDP payload and exclusive bind verified" in result.stdout, result.stdout + result.stderr[-800:])
    result = execute("socket-reuse-shared", reuse, "--dyld-cache", args.cache, "--dyld-start", "--network",
                     "--exec-timeout-ms", "10000", "--", "shared")
    check("reuse-port-shared-by-datagram-sockets", result.returncode == 0 and
          "a datagram to a shared port reaches one socket" in result.stdout, result.stdout + result.stderr[-800:])
    result = execute("socket-reuse-streams", reuse, "--dyld-cache", args.cache, "--dyld-start", "--network",
                     "--exec-timeout-ms", "10000", "--", "streams")
    check("reuse-port-sharing-of-streams-stops-explicitly", result.returncode == 134 and
          "SO_REUSEPORT shared binding is not implemented" in result.stderr, result.stdout + result.stderr[-800:])
    icmp = build_system_sample("NativeIcmpEcho", "icmp_echo.c")
    result = execute("icmp-echo", icmp, "--dyld-cache", args.cache, "--dyld-start", "--network",
                     "--exec-timeout-ms", "15000")
    check("icmp-datagram-echo-loopback-and-send-checks", result.returncode == 0 and
          "icmp echo reply from loopback id=0x1234 seq=7 bytes=44, redirect EPERM, short EINVAL" in result.stdout,
          result.stdout + result.stderr[-600:])
    receive_control = build_system_sample("NativeUdpReceiveControl", "udp_receive_control.c")
    result = execute("udp-receive-control", receive_control, "--dyld-cache", args.cache, "--dyld-start", "--network",
                     "--exec-timeout-ms", "10000")
    check("udp-recvmsg-ttl-tos-control-and-ctrunc", result.returncode == 0 and
          "TTL 77, TOS and MSG_CTRUNC delivered; IPv6 hop limit/class options kept" in result.stdout,
          result.stdout + result.stderr[-800:])
    pktinfo = build_system_sample("NativeUdpPacketInfo", "udp_packet_info.c")
    result = execute("udp-packet-info", pktinfo, "--dyld-cache", args.cache, "--dyld-start", "--network",
                     "--exec-timeout-ms", "10000")
    check("udp-recvpktinfo-wildcard-loopback-order-disable-and-family", result.returncode == 0 and
          "loopback index, zero spec_dst, 127.0.0.1, TTL/info/TOS, disable, IPv6 EINVAL and mapped IPv6 info verified" in result.stdout,
          result.stdout + result.stderr[-800:])
    multicast = build_system_sample("NativeMulticastOptions", "multicast_options.c")
    for state in ("offline", "online"):
        result = execute(f"multicast-options-{state}", multicast, "--dyld-cache", args.cache, "--dyld-start",
                         *(["--network"] if state == "online" else []), "--exec-timeout-ms", "15000", "--", state)
        check(f"multicast-groups-sources-shared-port-and-bound-interface-{state}", result.returncode == 0 and
              "groups, sources, shared port and bound interface verified" in result.stdout,
              result.stdout + result.stderr[-800:])
    names = build_system_sample("NativeLocalNames", "local_names.c")
    with tempfile.TemporaryDirectory(prefix="local-names-", ignore_cleanup_errors=True) as directory:
        result = execute("local-names", names, "--dyld-cache", args.cache, "--dyld-start", "--device-state", directory,
                         "--exec-timeout-ms", "15000")
    check("local-socket-paths-listen-accept-and-passed-files", result.returncode == 0 and
          "path, queue, readiness, wait and passed files verified" in result.stdout, result.stdout + result.stderr[-800:])
    gaps = build_system_sample("NativeKernelGaps", "kernel_gaps.c")
    for state in ("offline", "online"):
        with tempfile.TemporaryDirectory(prefix="kernel-gaps-", ignore_cleanup_errors=True) as directory:
            result = execute(f"kernel-gaps-{state}", gaps, "--dyld-cache", args.cache, "--dyld-start",
                             "--device-state", directory, *(["--network"] if state == "online" else []),
                             "--exec-timeout-ms", "40000", "--", state)
        check(f"sockets-devices-timers-limits-thread-state-and-ports-{state}", result.returncode == 0 and
              "sockets, devices, timers, limits, thread state and ports verified" in result.stdout,
              result.stdout + result.stderr[-800:])
    rules = build_system_sample("NativeFileRules", "file_rules.c")
    with tempfile.TemporaryDirectory(prefix="file-rules-", ignore_cleanup_errors=True) as directory:
        first, again = (execute(f"file-rules-{which}", rules, "--dyld-cache", args.cache, "--dyld-start",
                                "--device-state", directory, "--exec-timeout-ms", "30000", "--", which)
                        for which in ("first", "again"))
    check("file-flags-forks-named-pipes-and-attributes", first.returncode == 0 and
          "file flags, forks, named pipes and attributes verified" in first.stdout, first.stdout + first.stderr[-800:])
    check("file-flags-and-named-pipes-persist", again.returncode == 0 and
          "file flags and named pipes are still there" in again.stdout, again.stdout + again.stderr[-800:])
    waits = build_system_sample("NativeWaitSignals", "wait_signals.c")
    for state, signals in (("offline", 22), ("online", 26)):
        with tempfile.TemporaryDirectory(prefix="wait-signals-", ignore_cleanup_errors=True) as directory:
            result = execute(f"wait-signals-{state}", waits, "--dyld-cache", args.cache, "--dyld-start",
                             "--device-state", directory, *(["--network"] if state == "online" else []),
                             "--exec-timeout-ms", "40000", "--", state)
        check(f"signals-and-cancellation-end-file-waits-{state}", result.returncode == 0 and
              f"{signals} signals ended or repeated" in result.stdout, result.stdout + result.stderr[-800:])
    quiet_socket = build_system_sample("NativeSocketNoSignal", "socket_no_signal.c")
    result = execute("socket-no-signal", quiet_socket, "--dyld-cache", args.cache, "--dyld-start", "--network",
                     "--exec-timeout-ms", "10000")
    check("socket-no-signal-is-per-call-local-and-tcp", result.returncode == 0 and
          "per-call SIGPIPE and socket option verified" in result.stdout, result.stdout + result.stderr[-800:])
    delegation = build_system_sample("NativeNecpDelegation", "necp_delegation.c")
    with tempfile.TemporaryDirectory() as device:
        result = execute("necp-delegation", delegation, "--dyld-cache", args.cache, "--dyld-start",
                         "--network", "--device-state", device)
    check("necp-policy-identities-preserve-real-routes-and-parameters", result.returncode == 0 and
          "policy identities preserved, short values and duplicates parsed, real loopback unchanged, trailing flags effective"
          in result.stdout, result.stdout + result.stderr[-700:])
    flow_stats = build_system_sample("NativeNecpFlowStats", "necp_flow_stats.c")
    result = execute("necp-flow-stats", flow_stats, "--dyld-cache", args.cache, "--dyld-start")
    check("necp-add-flow-maps-statistics-arena", result.returncode == 0 and
          "necp flow stats add=0/0/0 mapped=1 distinct=1 registration=1 bad_addr=0x1234 removed=0 reuse=0/1 large=22"
          in result.stdout, result.stdout + result.stderr[-600:])
    context = build_system_sample("NativeNecpDomainContext", "necp_domain_context.c")
    with tempfile.TemporaryDirectory() as device:
        result = execute("necp-domain-context", context, "--dyld-cache", args.cache, "--dyld-start",
                         "--network", "--device-state", device)
    check("necp-domain-context-preserves-metadata-and-real-routes", result.returncode == 0 and
          "values, empty and duplicates preserved; real loopback unchanged; trailing flags effective"
          in result.stdout, result.stdout + result.stderr[-700:])
    bound = build_system_sample("NativeNecpBoundInterface", "necp_bound_interface.c")
    for mode, network, end in (("offline", [], "no other route"), ("online", ["--network"], "default route scoped")):
        result = execute("necp-bound-interface-" + mode, bound, "--dyld-cache", args.cache, "--dyld-start", *network)
        check("necp-path-bound-to-an-interface-" + mode, result.returncode == 0 and
              "NECP bound interface: lo0 local, unknown names ignored, " + end in result.stdout,
              result.stdout + result.stderr[-600:])
    offline = build_system_sample("NativeNecpOfflineRestrictions", "necp_offline_restrictions.c")
    result = execute("necp-offline-restrictions", offline, "--dyld-cache", args.cache, "--dyld-start")
    check("necp-offline-interface-restrictions-leave-path-unsatisfied", result.returncode == 0 and
          "NECP offline interface restrictions accepted; path unsatisfied as without them" in result.stdout,
          result.stdout + result.stderr[-600:])
    shutdown = build_system_sample("NativeSocketShutdown", "socket_shutdown.c")
    result = execute("socket-shutdown", shutdown, "--dyld-cache", args.cache, "--dyld-start")
    check("socket-shutdown-disconnected-and-error-order", result.returncode == 0 and
          "shutdown descriptor, mode and disconnected socket errors verified" in result.stdout,
          result.stdout + result.stderr[-500:])


def cpu(check, execute, args):
    power = build_system_sample("NativePowerShutdown", "power_shutdown.c")
    result = execute("power-shutdown", power, "--dyld-cache", args.cache, "--dyld-start")
    check("power-root-domain-shutdown-sysctl", result.returncode == 0 and
          "unstarted root domain and mobile write errors verified" in result.stdout, result.stdout + result.stderr[-500:])
    result = execute("kernel-build-uuid", power, "--dyld-cache", args.cache, "--dyld-start", "--", "kernel-uuid")
    match = re.search(r"^kernel build UUID ([0-9A-F]{8}(?:-[0-9A-F]{4}){3}-[0-9A-F]{12})$", result.stdout, re.M)
    # CodeView stores the GUID following "RSDS", in Windows GUID byte order.
    check("kernel-build-uuid-from-runner-codeview", result.returncode == 0 and bool(match) and
          b"RSDS" + uuid.UUID(match[1]).bytes_le in RUNNER.read_bytes(), result.stdout + result.stderr[-500:])
    result = execute("arm-cpu-brand", power, "--dyld-cache", args.cache, "--dyld-start", "--", "cpu-brand")
    check("unknown-arm-implementor-brand-string", result.returncode == 0 and
          "machdep.cpu.brand_string ARM architecture processor" in result.stdout, result.stdout + result.stderr[-500:])
    necp = build_system_sample("NativeNecpPath", "necp_path.c")
    result = execute("necp-path", necp, "--dyld-cache", args.cache, "--dyld-start")
    check("necp-offline-path-client-lifecycle", result.returncode == 0 and "updates drained" in result.stdout,
          result.stdout + result.stderr[-500:])
    half = build_system_sample("NativeHalfCompare", "fp16_compare.c", "-march=armv8.2-a+fp16")
    result = execute("fp16-compare", half, "--dyld-cache", args.cache, "--dyld-start")
    check("scalar-half-compare-nzcv-and-fpsr", result.returncode == 0 and
          result.stdout == "FP16 comparisons=2176, NZCV and FPSR matched\n"
                           "FP16 conditional comparisons=4096, NZCV and FPSR matched\n",
          result.stdout + result.stderr[-500:])
    # FEAT_FP16 data processing (RenderBox, QuartzCore, CoreGraphics, vImage):
    # every scalar, vector, by-element, pairwise, across-lanes and conversion
    # form against tests/fp16_reference.py's exact Arm ARM results and FPSR.
    half_arith = build_system_sample("NativeHalfArith", "fp16_arith.c", "-march=armv8.2-a+fp16")
    result = execute("fp16-arith", half_arith, "--dyld-cache", args.cache, "--dyld-start")
    check("half-precision-arithmetic-results-and-fpsr", result.returncode == 0 and
          result.stdout.endswith("FP16 arithmetic cases=34240 forms=477 mismatches=0\n"),
          result.stdout[-1500:] + result.stderr[-500:])
    # FEAT_FHM FMLAL/FMLSL{2} and FEAT_BF16 BFCVT/BFCVTN{2} (libBNNS), SQRSHL/
    # UQRSHL (libwebrtc, vImage, AudioToolboxCore): tests/simd_ext_reference.py.
    simd_ext = build_system_sample("NativeSimdExt", "simd_ext.c", "-march=armv8.6-a+fp16+fp16fml+bf16")
    result = execute("simd-ext", simd_ext, "--dyld-cache", args.cache, "--dyld-start")
    check("fhm-bf16-and-saturating-rounding-shift-results", result.returncode == 0 and
          result.stdout.endswith("SIMD extensions cases=19160 forms=132680 mismatches=0\n"),
          result.stdout[-1500:] + result.stderr[-500:])
    # ARMv8.3 FJCVTZS (JavaScriptCore on arm64e): FPToFixedJS result, Z flag
    # and FPSR for boundaries, NaN/Inf, signed zeros, subnormals, FZ and RMode.
    jsconvert = build_system_sample("NativeJavaScriptConvert", "javascript_convert.c")
    for mode, extra in (("precise", ()), ("fast", ("--fast-faults",))):
        result = execute(f"javascript-convert-{mode}", jsconvert, "--dyld-cache", args.cache, "--dyld-start", *extra)
        check(f"fjcvtzs-javascript-conversion-{mode}", result.returncode == 0 and
              result.stdout == "FJCVTZS cases=42 mismatches=0\n", result.stdout + result.stderr[-500:])
    # Send sparse first touches through the translator's checked fallback.
    # A site used once can stay direct, a repeatedly faulting one can be
    # recompiled. Both must observe revocation and unmapping.
    retry = build_system_sample("NativeFastmem", "fastmem_retry.c")
    for config, extra in (("precise", ()), ("fast", ("--fast-faults",))):
        for mode in ("single", "repeat", "single-write", "cas-write", "read"):
            label = f"fastmem-sparse-{config}-{mode}"
            result = execute(label, retry, "--dyld-cache", args.cache, "--dyld-start", *extra,
                             "--exec-timeout-ms", "15000", "--", mode,
                             env=dict(os.environ, IPA_FASTMEM_RECOMPILE="1"))
            pairs = 1 if mode.startswith("single") else 32
            success = f"sparse pairs={pairs} sum=125000250000 elapsed_us=" in result.stdout
            if mode in ("single", "repeat"):
                success = success and result.returncode == 0
            else:
                fault = "exclusive write" if mode == "cas-write" else mode.split("-")[-1]
                success = success and result.returncode == 134 and bool(
                    re.search(rf"\[exec\] stopped: {fault} fault at 0x[0-9a-f]+ size 8", result.stderr))
            check(label, success, result.stdout + result.stderr[-500:])


def pages(check, execute, args):
    freed = build_system_sample("NativeFreePages", "free_pages.c")
    result = execute("free-pages", freed, "--dyld-cache", args.cache, "--dyld-start")
    check("host-vm-statistics64", result.returncode == 0 and
          "host VM64 revisions, pageable backing and live anonymous pages verified" in result.stdout,
          result.stdout + result.stderr[-500:])
    check("madvise-free-private-range-and-holes", result.returncode == 0 and
          "adjacent data, read-only mapping, hole and null verified" in result.stdout, result.stdout + result.stderr[-500:])
    check("host-vm-and-available-memory", result.returncode == 0 and
          "touched pages and application memory allowance verified" in result.stdout, result.stdout + result.stderr[-500:])
    check("mlock-overlap-and-unwire", result.returncode == 0 and
          "overlapping page locks, unwire, overflow and hole verified" in result.stdout, result.stdout + result.stderr[-500:])
    check("task-basic-info-64", result.returncode == 0 and
          "task basic sizes, terminated CPU time and reply length verified" in result.stdout, result.stdout + result.stderr[-500:])
    check("task-events-info", result.returncode == 0 and
          "task events reply length and live Mach, Unix and IPC counters verified" in result.stdout,
          result.stdout + result.stderr[-500:])
    encoding_app = build_system_sample("NativeTextEncoding", "text_encoding.m", "-framework", "Foundation", "-fobjc-arc")
    (encoding_app / "encoding.json").write_bytes('{"message":"中文"}\n'.encode("utf-8"))
    result = execute("text-encoding", encoding_app, "--dyld-cache", args.cache, "--dyld-start")
    check("read-only-xattrs-and-foundation-text-encoding", result.returncode == 0 and
          "read-only absent xattrs: ENOATTR" in result.stdout and
          "writable text metadata: stored bytes, size, ERANGE and removal verified" in result.stdout,
          result.stdout + result.stderr[-1000:])
    vnode_attrs = build_system_sample("NativeVnodeAttributes", "vnode_attributes.c")
    result = execute("vnode-attrs", vnode_attrs, "--dyld-cache", args.cache, "--dyld-start")
    check("getattrlist-returned-vnode-fields", result.returncode == 0 and
          "variable offset and both short lengths verified" in result.stdout and
          "parent, extended link and device identity verified" in result.stdout, result.stdout + result.stderr[-500:])
    if (args.cache.parent / "rootfs.tar").exists():
        with tempfile.TemporaryDirectory() as directory:
            vnode_args = (vnode_attrs, "--dyld-cache", args.cache, "--dyld-start", "--device-state", directory, "--")
            written = execute("vnode-birth-write", *vnode_args, "birth-write")
            reopened = execute("vnode-birth-read", *vnode_args, "birth-read")
            check("setattrlist-creation-time-and-reopened-vnode", written.returncode == 0 and
                  "size and permission order verified" in written.stdout and reopened.returncode == 0 and
                  "20/40-byte attribute records" in reopened.stdout,
                  (written.stdout + written.stderr[-500:], reopened.stdout + reopened.stderr[-500:]))
            written = execute("vnode-utimes-write", *vnode_args, "times-write")
            reopened = execute("vnode-utimes-read", *vnode_args, "times-read")
            check("utimes-and-futimes-through-restart", written.returncode == 0 and
                  "error order and content changes verified" in written.stdout and reopened.returncode == 0 and
                  "reopened distinct timeval timestamps" in reopened.stdout,
                  (written.stdout + written.stderr[-500:], reopened.stdout + reopened.stderr[-500:]))
        for name, source, expected in (
                ("TimevalBoundary", "timeval_boundary.c", "timeval boundary"),
                ("AttributeTimeBoundary", "attribute_time_boundary.c", "attribute time boundary")):
            boundary = build_system_sample("Native" + name, source)
            with tempfile.TemporaryDirectory() as directory:
                options = (boundary, "--dyld-cache", args.cache, "--dyld-start", "--device-state", directory)
                written = execute(name.lower() + "-write", *options)
                reopened = execute(name.lower() + "-read", *options, "--", "read")
                check(name.lower() + "-apfs-boundaries-and-restart", written.returncode == 0 and
                      expected in written.stdout and reopened.returncode == 0 and
                      expected + " persisted" in reopened.stdout,
                      (written.stdout + written.stderr[-500:], reopened.stdout + reopened.stderr[-500:]))
        foundation_time = build_system_sample("NativeFoundationFileTime", "foundation_file_time.m",
                                              "-framework", "Foundation", "-fobjc-arc")
        rounding = execute("foundation-file-time-rounding", foundation_time, "--dyld-cache", args.cache,
                           "--dyld-start", "--", "1797240000", "999999500")
        check("foundation-rounded-microseconds-cross-second", rounding.returncode == 0 and
              "ok=1 error=none" in rounding.stdout and
              "at=1797240001,0 mt=1797240001,0" in rounding.stdout, rounding.stdout + rounding.stderr[-500:])
        birth_bound = build_system_sample("NativeFileBirthBound", "file_birth_bound.c")
        bounded = execute("file-birth-bound", birth_bound, "--dyld-cache", args.cache, "--dyld-start")
        check("atime-bounds-default-mtime-and-permissions-preserve-birth", bounded.returncode == 0 and
              "atime-only bounds default mtime; non-time attribute preserves explicit birth" in bounded.stdout,
              bounded.stdout + bounded.stderr[-500:])
        check("finderinfo-xattr-and-vnode-records", result.returncode == 0 and
              "path and fd name lists verified" in result.stdout and
              "required error and optional zero slot verified" in result.stdout, result.stdout + result.stderr[-500:])
        check("getattrlistbulk-record-boundary-and-resume", result.returncode == 0 and
              "bulk directory records, short buffer, resume and EOF verified" in result.stdout,
              result.stdout + result.stderr[-500:])
        check("file-fork-size-and-allocation-in-bulk-and-fd-records", result.returncode == 0 and
              "data and resource fork sizes and allocations match stat" in result.stdout,
              result.stdout + result.stderr[-500:])
        check("open-symlink-and-fgetattrlist", result.returncode == 0 and
              "intermediate link traversal and invalid descriptor verified" in result.stdout,
              result.stdout + result.stderr[-500:])
        check("writev-console-pipe-vnode", result.returncode == 0 and
              "gathered output\n" in result.stdout and "unlinked file writev verified" in result.stdout,
              result.stdout + result.stderr[-500:])
        cost = build_system_sample("NativeLookupCost", "vfs_lookup_cost.c")
        measured = execute("lookup-cost", cost, "--dyld-cache", args.cache, "--dyld-start")
        check("vfs-archive-cache-data-and-missing-lookups", measured.returncode == 0 and
              "2000 lookups verified" in measured.stdout, measured.stdout + measured.stderr[-500:])
    flags = build_system_sample("NativeFileFlags", "file_flags.c")
    with tempfile.TemporaryDirectory() as directory:
        result = execute("file-flags", flags, "--dyld-cache", args.cache, "--dyld-start", "--device-state", directory)
    check("data-volume-chflags-and-errors", result.returncode == 0 and
          "read-only volume and missing vnode rejected" in result.stdout, result.stdout + result.stderr[-500:])
    changes = build_system_sample("NativeDirectoryChanges", "directory_changes.c")
    with tempfile.TemporaryDirectory() as directory:
        result = execute("directory-changes", changes, "--dyld-cache", args.cache, "--dyld-start", "--device-state", directory)
    check("names-are-looked-up-again-after-directory-changes", result.returncode == 0 and
          "changed directories are looked up again; renamex_np swap and exclusive; O_SEARCH" in result.stdout, result.stdout + result.stderr[-500:])
    pipes = build_system_sample("NativePipes", "pipes.c")
    result = execute("pipes", pipes, "--dyld-cache", args.cache, "--dyld-start", "--exec-timeout-ms", "12000")
    check("pipe-data-alias-flags-wakeup-and-eof", result.returncode == 0 and
          "thread wakeup and EOF verified" in result.stdout, result.stdout + result.stderr[-500:])
    check("standard-stream-dup-redirection-and-close", result.returncode == 0 and
          "saved stdout\nrestored stdout\n" in result.stdout and "saved stderr" not in result.stdout and
          "saved stderr\n" in result.stderr and "restored stdout" not in result.stderr,
          result.stdout + result.stderr[-500:])
    pipe_watch = build_system_sample("NativePipeWatch", "pipe_watch.c")
    result = execute("pipe-watch", pipe_watch, "--dyld-cache", args.cache, "--dyld-start",
                     "--exec-timeout-ms", "12000")
    check("pipe-watch-fd-reuse-growth-low-water-and-final-close", result.returncode == 0 and
          "pipe watch dup2=128 growth=65536 low water, EOF and 64 idle pipes verified scans=1000" in result.stdout,
          result.stdout + result.stderr[-500:])


def translations(check, execute, args):
    # Translated code: shared by threads, reused by the next launch, and never
    # entered when the guest instructions at that address are others.
    with tempfile.TemporaryDirectory() as directory:
        programs = {step: build_system_sample(f"NativeTranslations{step}", "translations.c", f"-DSTEP={step}") for step in (3, 5)}
        value = {step: functools.reduce(lambda v, _: (v * step + 1) % 2**64, range(20000), 1) for step in programs}
        def translated(step, mode=()):
            result = execute(f"translations-{step}", programs[step], "--dyld-cache", args.cache, "--dyld-start",
                             "--host-cache", directory, *mode)
            counts = re.search(r"\[translations\] (\d+) compiled, (\d+) of (\d+) stored blocks used, (\d+) outdated", result.stderr)
            # A block of the last run's history is checked by a worker before a thread enters it, and counted there.
            ahead = re.search(r"\[translations\] prepared (\d+) of \d+ recorded blocks", result.stderr)
            ok = result.returncode == 0 and f"step {step} result {value[step]}\n" in result.stdout
            if not counts:
                return ok, None
            compiled, used, stored, outdated = map(int, counts.groups())
            return ok, (compiled, used + (int(ahead[1]) if ahead else 0), stored, outdated)
        cold, warm, stale = translated(3), translated(3), None
        store = Path(directory) / "translations"
        shutil.copyfile(store / "dev.ipaworkbench.native.nativetranslations3.bin",
                        store / "dev.ipaworkbench.native.nativetranslations5.bin")
        stale = translated(5)
        # Every launch adds a segment. Without the end of the last one, or with
        # a wrong byte in it, a launch uses the others and puts its own there.
        damaged = store / "dev.ipaworkbench.native.nativetranslations5.bin"
        runs = [translated(5)]
        for damage in ("cut", "byte"):
            data = bytearray(damaged.read_bytes())
            if damage == "cut":
                del data[-1000:]
            else:
                data[-1000] ^= 0x40
            damaged.write_bytes(data)
            runs += [translated(5), translated(5)]
        check("translations-with-a-damaged-end-are-repaired",
              all(run[0] and run[1] and run[1][1] > 1000 and run[1][3] == 0 for run in runs) and
              all(broken[1][2] == before[1][2] and repaired[1][2] == broken[1][2] + broken[1][0]
                  for before, broken, repaired in (runs[:3], runs[2:])), runs)
        # Change the hot/cold boundary without changing the payload or its size.
        # FileHeader is four u64s, then SegmentHeader starts with magic,
        # checksum, code_offset, code_size, cold_offset and cold_size.
        data = bytearray(damaged.read_bytes())
        hot, cold_offset, cold_bytes = struct.unpack_from("<3Q", data, 32 + 3 * 8)
        struct.pack_into("<3Q", data, 32 + 3 * 8, hot + 1, cold_offset, cold_bytes - 1)
        damaged.write_bytes(data)
        boundary = translated(5)
        check("translations-reject-damaged-segment-boundaries",
              boundary[0] and boundary[1] and boundary[1][2] == 0, boundary)
        fast = translated(3, ("--fast-faults",)), translated(3, ("--fast-faults",))
        shutil.copyfile(store / "dev.ipaworkbench.native.nativetranslations3.bin",
                        store / "dev.ipaworkbench.native.nativetranslations5.bin")
        stale_fast = translated(5, ("--fast-faults",))
        check("translations-shared-stored-and-checked-against-guest-code",
              all(run[0] and run[1] for run in (cold, warm, stale, *fast)) and cold[1][0] > 1000 and cold[1][2] == 0 and
              warm[1][0] < cold[1][0] / 20 and warm[1][1] > cold[1][0] * .9 and warm[1][3] == 0 and
              stale[1][1] > 1000 and stale[1][3] > 0 and fast[0][1][2] == 0 and fast[1][1][1] > 1000 and
              stale_fast[0] and stale_fast[1] and stale_fast[1][3] > 0, [cold, warm, stale, fast, stale_fast])
    verify_image_code(execute, check, args.cache)
    # The images of a large App move on every launch, so its stored blocks
    # grow. The file must neither stop a launch nor keep growing.
    with tempfile.TemporaryDirectory() as directory:
        capacity = build_system_sample("NativeCodeCapacity", "code_capacity.c")
        launches = []
        for first, maps in ((0, 40), (40, 36), (76, 40), (116, 1), (117, 1)):
            result = execute(f"code-capacity-{first}", capacity, "--dyld-cache", args.cache, "--dyld-start",
                             "--host-cache", directory, "--", first, maps)
            loaded = re.search(r"\[translations\] loaded: (\d+) blocks", result.stderr)
            launches.append((result.returncode, f"code capacity entries={maps * 32768} verified" in result.stdout,
                             int(loaded[1]) if loaded else 0))
        check("translations-of-moving-images-stay-within-the-directory",
              all(code == 0 and ok for code, ok, _ in launches) and launches[0][2] == 0 and
              launches[1][2] >= 40 * 32768 and all(76 * 32768 <= count <= 7 << 19 for _, _, count in launches[2:]), launches)
    if (args.cache.parent / "rootfs.tar").is_file():
        banded = build_system_sample("NativeBandedDraw", "banded_draw.m", "-framework", "UIKit", "-framework", "QuartzCore",
                                     "-framework", "CoreGraphics", "-framework", "Foundation", "-fobjc-arc", "-lobjc")
        result = execute("banded-draw", banded, "--dyld-cache", args.cache, "--dyld-start")
        check("recorded-layer-tree-replays-in-bands", result.returncode == 0 and "banded drawing verified" in result.stdout,
              result.stdout[-1500:] + result.stderr[-400:])


def filesystem(check, execute, args):
    snapshot = build_system_sample("NativeDyldSnapshot", "dyld_snapshot.c")
    result = execute("dyld-snapshot", snapshot, "--dyld-cache", args.cache, "--dyld-start")
    check("dyld-snapshots-of-the-own-process-and-remap-with-protections", result.returncode == 0 and
          "dyld snapshot of this process and mach_vm_remap_new verified" in result.stdout, result.stdout + result.stderr[-500:])
    # The place of an untagged reservation follows from its size, whatever else is mapped.
    places_app = build_system_sample("NativeImagePlaces", "image_places.c")
    places = []
    for noise in (0, 3, 11):
        result = execute(f"image-places-{noise}", places_app, "--dyld-cache", args.cache, "--dyld-start", "--", noise)
        found = re.search(r"image places((?: [0-9a-f]+){24})", result.stdout)
        places.append((result.returncode, "reservations verified" in result.stdout, found[1].split() if found else []))
    check("image-reservations-keep-their-places-between-launches",
          all(code == 0 and ok and len(at) == 24 for code, ok, at in places) and
          places[0][2] == places[1][2] == places[2][2], places)
    volume_attrs = build_system_sample("NativeVolumeAttributes", "volume_attributes.c")
    result = execute("volume-attributes", volume_attrs, "--dyld-cache", args.cache, "--dyld-start")
    check("statfs-data-volume-and-process-fd-limits", result.returncode == 0 and
          "NOFILE soft and hard limits enforced" in result.stdout and
          (not (args.cache.parent / "rootfs.tar").exists() or ("descriptor and enumeration agree" in result.stdout and
                                                                 "mount names agree with statfs" in result.stdout)),
          result.stdout + result.stderr[-500:])
    check("volume-attribute-masks-layout-and-pathconf", result.returncode == 0 and
          "volume packed=140 compact=136 interface=802 valid=c02 unavailable=time,label,uuid" in result.stdout,
          result.stdout + result.stderr[-500:])
    check("volume-flags-before-capabilities", result.returncode == 0 and
          "bundle mount flags=5001 interfaces=802" in result.stdout and
          (not (args.cache.parent / "rootfs.tar").exists() or "data mount flags=1000" in result.stdout),
          result.stdout + result.stderr[-500:])
    filesystem_policy = build_system_sample("NativeFilesystemPolicy", "filesystem_policy.c")
    if (args.cache.parent / "rootfs.tar").exists():
        with tempfile.TemporaryDirectory() as directory:
            chown_args = (filesystem_policy, "--dyld-cache", args.cache, "--dyld-start", "--device-state", directory, "--")
            created = execute("chown-prepare", *chown_args, "chown-create")
            changed_group = False
            for volume in Path(directory).rglob("volume.sqlite3"):
                # Start from an owned file restored with a different group.
                # The mobile process itself cannot assign this foreign GID.
                with sqlite3.connect(volume) as db:
                    changed_group |= db.execute("UPDATE nodes SET gid=20 WHERE path=?",
                                                ("/private/var/tmp/chown-policy-test",)).rowcount == 1
                db.close()
            changed = execute("chown-change", *chown_args, "chown-change")
            restored = execute("chown-readback", *chown_args, "chown-readback")
            check("vnode-chown-permissions-and-persistent-group", created.returncode == 0 and changed_group and
                  changed.returncode == 0 and restored.returncode == 0 and
                  "persisted chown group" in restored.stdout, (created.returncode, changed.returncode, restored.stdout))
    if (args.cache.parent / "rootfs.tar").exists():
        guard_vectors = build_system_sample("NativeGuardVectors", "guard_vectors.c")
        result = execute("guard-vectors", guard_vectors, "--dyld-cache", args.cache, "--dyld-start")
        check("guarded-vnode-writev", result.returncode == 0 and "guarded vectors verified" in result.stdout,
              result.stdout + result.stderr[-700:])
        guard_protected = build_system_sample("NativeGuardProtected", "guard_protected.c")
        result = execute("guard-protected", guard_protected, "--dyld-cache", args.cache, "--dyld-start")
        check("guarded-protected-open", result.returncode == 0 and "guarded protected open verified" in result.stdout,
              result.stdout + result.stderr[-700:])
    guard_sockets = build_system_sample("NativeGuardSockets", "guard_sockets.c")
    result = execute("guard-sockets", guard_sockets, "--dyld-cache", args.cache, "--dyld-start")
    check("guarded-socket-write-writev-pwrite", result.returncode == 0 and
          "guarded sockets: local TCP UDP stream and datagram verified" in result.stdout,
          result.stdout + result.stderr[-700:])
    for action, reason, flavor in (("local", "WRITE", 64), ("inet", "WRITE", 64),
                                   ("write", "WRITE", 64), ("close", "CLOSE", 1),
                                   ("dup", "DUP", 2), ("clear", "NOCLOEXEC", 4)):
        result = execute("guard-sockets-" + action, guard_sockets, "--dyld-cache", args.cache, "--dyld-start", "--", action)
        fault = re.search(rf"EXC_GUARD FD {reason} fd=(\d+) flavor={flavor} code=(0x[0-9a-f]+) subcode=0x15\b", result.stderr)
        check("guarded-socket-" + action, result.returncode == 134 and fault is not None and
              int(fault[2], 16) == (2 << 61 | flavor << 32 | int(fault[1])), result.stderr[-900:])
    queue_guard = build_system_sample("NativeGuardQueue", "queue_guard_probe.c")
    result = execute("guard-queue", queue_guard, "--dyld-cache", args.cache, "--dyld-start")
    check("guarded-kqueue-replace-close-pwrite", result.returncode == 0 and "guarded queue verified" in result.stdout,
          result.stdout + result.stderr[-700:])
    result = execute("filesystem-policy", filesystem_policy, "--dyld-cache", args.cache, "--dyld-start")
    check("thread-materialize-policy-and-guarded-file-operations", result.returncode == 0 and
          "process and two threads isolated" in result.stdout and
          (not (args.cache.parent / "rootfs.tar").exists() or "mismatch preserved bytes and descriptor" in result.stdout),
          result.stdout + result.stderr[-700:])
    check("change-fdguard-add-replace-remove", result.returncode == 0 and
          (not (args.cache.parent / "rootfs.tar").exists() or
           "change_fdguard_np: add, replace, remove and their errors verified" in result.stdout),
          result.stdout + result.stderr[-700:])
    check("setattrlist-data-protection-class-without-file-protection", result.returncode == 0 and
          (not (args.cache.parent / "rootfs.tar").exists() or
           "setattrlist data protection class: accepted without file protection" in result.stdout),
          result.stdout + result.stderr[-700:])
    check("vnode-note-write-on-file-writes", result.returncode == 0 and
          (not (args.cache.parent / "rootfs.tar").exists() or
           "vnode NOTE_WRITE: write, pwrite and writev posted" in result.stdout), result.stdout + result.stderr[-700:])
    check("nested-kqueue-read-filter", result.returncode == 0 and
          (not (args.cache.parent / "rootfs.tar").exists() or
           "nested kqueue: EVFILT_READ data=kq_count" in result.stdout), result.stdout + result.stderr[-700:])
    check("vfs-generic-conf-matches-statfs-type", result.returncode == 0 and
          (not (args.cache.parent / "rootfs.tar").exists() or
           "vfs.generic: ipa-memfs typenum=2 refcount=1, unknown ENOENT" in result.stdout), result.stdout + result.stderr[-700:])
    file_locks =build_system_sample("NativeFileLocks", "file_locks.c")
    result = execute("file-locks", file_locks, "--dyld-cache", args.cache, "--dyld-start")
    expected = "dup and final close verified" if (args.cache.parent / "rootfs.tar").exists() else "no data volume"
    check("ofd-byte-range-locks-and-open-file-lifetime", result.returncode == 0 and expected in result.stdout,
          result.stdout + result.stderr[-500:])
    if (args.cache.parent / "rootfs.tar").exists():
        check("ofd-timeout-and-writer-wakeup", result.returncode == 0 and "blocked writer acquired on unlock" in result.stdout,
              result.stdout + result.stderr[-500:])
        check("vnode-rename-unlink-clear-and-vanished-fd", result.returncode == 0 and
              "clear, fd reuse and vanish verified" in result.stdout, result.stdout + result.stderr[-500:])
        check("vnode-binary-xattr-create-replace-and-unlink", result.returncode == 0 and
              "create/replace and unlinked vnode verified" in result.stdout, result.stdout + result.stderr[-500:])
        for name, source, flags, marker in (
            ("NativeSharedFile", "shared_file.c", [], "unlink and last close verified"),
            ("NativeSharedFileEOF", "shared_file_eof.c", [], "vnode EOF: SIGBUS, growth, aliases, shrink, regrowth verified"),
            ("NativeJitICache", "jit_icache.c", [], "JIT alias rewrites visible after icache invalidation: 48 rounds"),
            ("NativeDispatchRace", "dispatch_race.c", ["-march=armv8.1-a+crc"], ", 0 wrong"),
            ("NativeZeroLineFault", "zero_line_fault.c", [], "DC ZVA: 64 protection faults recovered"),
            ("NativeJitPatches", "jit_patches.c", [], "JIT patches from 4 threads in shared pages: 20000 rounds each verified"),
            ("NativeSQLiteWAL", "sqlite_wal.c", ["-lsqlite3"], "checkpoint and reopened integrity verified"),
            ("NativeWakeupMonitor", "wakeup_monitor.c", [], "ESRCH/EFAULT/EINVAL verified"),
            ("NativeThreadCpuLimit", "thread_cpu_limit.c", [], "thread CPU limits verified"),
            ("NativeExtensionKinds", "extension_kinds.c", [], "generic extension without a resource"),
            ("NativeGradeCputype", "grade_cputype.c", [],
             "grade_cputype kind=0xd4e00005 fmt=S: arm64e 12/11/0, arm64 10/9, others 0; EINVAL/EFAULT verified"),
        ):
            app = build_system_sample(name, source, *flags)
            if source == "thread_cpu_limit.c":
                def throttle():
                    result = execute(name, app, "--dyld-cache", args.cache, "--dyld-start")
                    passed = result.returncode == 0 and marker in result.stdout
                    measured = result.returncode == 4 and "300 ms of work: free " in result.stdout
                    return passed or measured, passed, result.stdout + result.stderr[-500:]
                check.measure(name, throttle)
                continue
            result = execute(name, app, "--dyld-cache", args.cache, "--dyld-start")
            check(name, result.returncode == 0 and marker in result.stdout, result.stdout + result.stderr[-500:])
    purgeable = build_system_sample("NativePurgeable", "purgeable.c")
    result = execute("purgeable-vm", purgeable, "--dyld-cache", args.cache, "--dyld-start")
    check("purgeable-object-state-across-split-entries", result.returncode == 0 and
          "discarded bytes, protection and copyout verified" in result.stdout, result.stdout + result.stderr[-500:])
    check("purgeable-task-info-revisions-and-live-residency", result.returncode == 0 and
          "split entry sizes and resident ledgers verified" in result.stdout, result.stdout + result.stderr[-500:])


def cpu_limits(check, execute, args):
    # process_policy RUSAGE_CPU (task_policy.c task_set_cpuusage) and the
    # per-thread cpu_time ledger: below the limit the app runs on, above it
    # the unimplemented EXC_RESOURCE delivery stops by name.
    cpu_monitor = build_system_sample("NativeCpuMonitor", "cpu_monitor.c")
    result = execute("cpu-monitor", cpu_monitor, "--dyld-cache", args.cache, "--dyld-start")
    check("cpu-monitor-policy-defaults-caps-matrix-restore-resume", result.returncode == 0 and
          "cpu monitor policy verified" in result.stdout, result.stdout + result.stderr[-500:])
    result = execute("cpu-monitor-idle", cpu_monitor, "--dyld-cache", args.cache, "--dyld-start", "--", "idle")
    check("cpu-monitor-threads-under-limit-run-on", result.returncode == 0 and
          "stayed under 10% of 1 s" in result.stdout, result.stdout + result.stderr[-500:])
    result = execute("cpu-monitor-exceed", cpu_monitor, "--dyld-cache", args.cache, "--dyld-start", "--", "exceed")
    check("cpu-monitor-new-thread-over-limit-stops-by-name", result.returncode == 134 and
          "CPU usage monitor EXC_RESOURCE" in result.stderr and "busy thread was not stopped" not in result.stdout,
          result.stdout + result.stderr[-500:])


def containers(check, execute, args):
    persona_host = build_system_sample("NativePersonaHost", "persona_host.c")
    result = execute("persona-host", persona_host, "--dyld-cache", args.cache, "--dyld-start")
    check("persona-calls-unentitled-and-host-priv-boundary", result.returncode == 0 and
          "persona alloc=1 palloc=1 dealloc=1 get=3 foreign=1 own=3 nopath=22 foreign_path=1 self=3 other=1 "
          "find=3/0 nothing=22 badtype=22 badversion=22 unknown=78" in result.stdout and
          "host set=4 special=4/0 flags=0/0 mode=0/0" in result.stdout and
          (not (args.cache.parent / "rootfs.tar").exists() or
           "open data_missing=2 root_missing=2 root_create=30 file_parent=20 keybags=0/40700/0 logs=0/40755/0"
           in result.stdout), result.stdout + result.stderr[-500:])
    # The containers' containermanagerd records (data_volume.cpp
    # container_metadata): class 1 without and class 2 with the mobile user
    # identity, binary, and the same container UUIDs on the next launch.
    metadata_app = build_system_sample("NativeContainerMetadata", "container_metadata.m", "-framework", "Foundation",
                                       "-lobjc", "-fobjc-arc")
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
        runs = [execute(f"container-metadata-{n}", metadata_app, "--dyld-cache", args.cache, "--dyld-start",
                        "--device-state", Path(directory) / "device") for n in range(2)]
    uuids = [[line for line in r.stdout.splitlines() if line.endswith(tuple("0123456789ABCDEF")) and " uuid " in line]
             for r in runs]
    check("container-metadata-bundle-and-data-records-stable", all(r.returncode == 0 and
          "container metadata bundle=1 data=1" in r.stdout for r in runs) and len(uuids[0]) == 2 and
          uuids[0] == uuids[1], "".join(r.stdout + r.stderr[-400:] for r in runs))
    data_files = subprocess.run([sys.executable, str(ROOT / "tests/verify_data_files.py"), "--runner", str(RUNNER)],
                                capture_output=True, text=True, encoding="utf8", errors="replace")
    check("large-files-and-legacy-volume-migration", data_files.returncode == 0 and
          "PASS data files:" in data_files.stdout, data_files.stdout + data_files.stderr[-1500:])


def vm(check, execute, args):
    vm_ipc = build_system_sample("NativeVMIPC", "vm_ipc.c")
    result = execute("vm-traps", vm_ipc, "--dyld-cache", args.cache, "--dyld-start",
                     "--exec-timeout-ms", "16000")
    check("vm-traps-order-copy-failure-overflow-and-right-loss",
          result.returncode == 0 and
          "vm traps: invalid task, copyin, copyout retained, zero, overflow, revoked, reacquired" in result.stdout,
          result.stdout + result.stderr[-600:])
    for mode, expected in (
            ("access", "vm access: target, invalid bits, zero, overflow, read-only, max, gap, shared state and revoke verified"),
            ("rpc", "vm MIG: request sizes, wrong host right, original bytes, state and clipped deallocation verified"),
            ("get", "vm access get rounds=8000 ipc=20000 verified"),
            ("protect", "vm access protect rounds=8000 ipc=20000 verified")):
        params = ["4", "2000", "refs", mode] if mode in ("get", "protect") else [mode]
        result = execute("vm-access-" + mode, vm_ipc, "--dyld-cache", args.cache, "--dyld-start",
                         "--exec-timeout-ms", "16000", "--", *params)
        check("vm-access-" + mode, result.returncode == 0 and expected in result.stdout,
              result.stdout + result.stderr[-600:])
    for mode in ("type", "refs"):
        result = execute("vm-ipc-" + mode, vm_ipc, "--dyld-cache", args.cache, "--dyld-start",
                         "--exec-timeout-ms", "16000", "--", "4", "2000", mode)
        check("vm-concurrent-anonymous-pages-and-port-" + mode,
              result.returncode == 0 and "vm pages=8000 ipc=20000 verified elapsed_us=" in result.stdout,
              result.stdout + result.stderr[-600:])
    traced = execute("ipc-holds", vm_ipc, "--dyld-cache", args.cache, "--dyld-start",
                     "--exec-timeout-ms", "16000", "--", "4", "2000", "type",
                     env=dict(os.environ, IPA_TRACE_IPC_HOLDS="1"))
    with tempfile.TemporaryDirectory(dir=REPORTS) as tmp:
        trace_path = Path(tmp) / "ipc.log"
        trace_path.write_text(traced.stderr, encoding="utf8")
        validation = subprocess.run([sys.executable, ROOT / "tests/verify_ipc_holds.py", trace_path],
                                    capture_output=True, text=True, encoding="utf8", errors="replace", timeout=30)
    check("ipc-domain-ownership-wait-overlap-and-trace-integrity",
          traced.returncode == 0 and "vm pages=8000 ipc=20000 verified" in traced.stdout
          and validation.returncode == 0 and "PASS IPC overlap" in validation.stdout,
          traced.stdout + validation.stdout + validation.stderr[-1000:])
    vm_stats = build_system_sample("NativeVMStatsIPC", "vm_stats_ipc.c")
    stats = execute("vm-stats-ipc", vm_stats, "--dyld-cache", args.cache, "--dyld-start",
                    "--exec-timeout-ms", "16000")
    check("concurrent-vm-sampling-wiring-and-port-references",
          stats.returncode == 0 and "vm stats 48 queries ipc=100000 verified" in stats.stdout,
          stats.stdout + stats.stderr[-600:])
    wire_count = build_system_sample("NativeVMWireCount", "vm_wire_count.c")
    result = execute("vm-wire-count", wire_count, "--dyld-cache", args.cache, "--dyld-start",
                     "--exec-timeout-ms", "16000")
    check("hw-usermem-alias-depth-unmap-and-live-wire-count",
          result.returncode == 0 and "wire aliases 4,3,1,0 depth and removal verified queries=64" in result.stdout,
          result.stdout + result.stderr[-600:])
    vm_read = build_system_sample("NativeVMRead", "vm_read.c")
    result = execute("vm-read", vm_read, "--dyld-cache", args.cache, "--dyld-start")
    check("vm-read-snapshots-lifetime-and-errors", result.returncode == 0 and
          "independent lifetime, zero length and errors verified" in result.stdout,
          result.stdout + result.stderr[-500:])


def threads(check, execute, args):
    permanent = build_system_sample("NativePermanentVM", "permanent_vm.c")
    yield_app = build_system_sample("NativeSchedulerYield", "scheduler_yield.c")
    result = execute("scheduler-yield", yield_app, "--dyld-cache", args.cache, "--dyld-start")
    check("swtch-idle-and-competing-threads", result.returncode == 0 and
          "idle, competing, and joined worker verified" in result.stdout, result.stdout + result.stderr[-500:])
    result = execute("permanent-vm", permanent, "--dyld-cache", args.cache, "--dyld-start")
    check("permanent-anonymous-map-max-protection-and-reservation", result.returncode == 0 and
          "clipped removal and reserved addresses verified" in result.stdout, result.stdout + result.stderr[-500:])
    io_main = build_system_sample("NativeIOMain", "io_main.c")
    result = execute("io-main", io_main, "--dyld-cache", args.cache, "--dyld-start", no_device_tree=True)
    check("ioresources-published-and-absent-paths", result.returncode == 0 and
          "IOResources: absent child null, surface child coalesced" in result.stdout, result.stdout + result.stderr[-400:])
    check("host-device-port-version-and-absent-device-tree-entry", result.returncode == 0 and
          "device port coalesced, version 20210810, absent entry 0" in result.stdout, result.stdout + result.stderr[-400:])
    check("absent-device-tree-iterator", result.returncode == 0 and
          "IODeviceTree iterator flat/recursive=e00002c2" in result.stdout, result.stdout + result.stderr[-400:])
    threaded = build_system_sample("NativeThreads", "threads.c")
    named_sems = build_system_sample("NativeNamedSemaphores", "named_semaphores.c")
    result = execute("named-semaphores", named_sems, "--dyld-cache", args.cache, "--dyld-start")
    check("named-semaphore-unlink-and-independent-reopen", result.returncode == 0 and
          "initial grants 2, empty EAGAIN, unlinked handles shared 1 grant, new object independent" in result.stdout,
          result.stdout + result.stderr[-600:])
    report = REPORTS / "native-dyld-threads.json"
    result = execute("threads", threaded, "--dyld-cache", args.cache, "--dyld-start", "--report", report)
    data = json.loads(report.read_text(encoding="utf-8"))
    totals = "atomic=1600000/1600000 cas=400000/400000 mutex=80000/80000 returned=64\nthreads ok\n"
    check("real-pthread-eight-threads", result.returncode == 0 and result.stdout == totals
          and data["result"]["stdout"] == totals and data["result"]["fault"] is None, data)
    conditions = build_system_sample("NativeConditions", "conditions.c")
    result = execute("conditions", conditions, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel")
    check("real-pthread-condition-signal-broadcast-timeout", result.returncode == 0 and
          result.stdout == "cond waiters=3 signalled=1 broadcast=2 timeout=60\n" and
          all(f"sys {n} " in result.stderr for n in (303, 304, 305)), result.stdout + result.stderr[-450:])
    rwlocks = build_system_sample("NativeRwlocks", "rwlocks.c")
    result = execute("rwlocks", rwlocks, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel")
    check("real-pthread-contended-readers-and-writers", result.returncode == 0 and
          result.stdout == "rwlock concurrent_readers=3 writes=400 mirror=400 conflicts=0\n" and
          all(f"sys {n} " in result.stderr for n in (306, 307, 308)), result.stdout + result.stderr[-500:])
    cancellation = build_system_sample("NativeCancellation", "cancellation.c")
    result = execute("cancellation", cancellation, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel")
    check("real-pthread-cancellation-and-cleanup", result.returncode == 0 and
          result.stdout == "cancel joined=2 cleanup=2\n" and
          all(f"sys {n} " in result.stderr for n in (332, 333)), result.stdout + result.stderr[-500:])
    for mode in ("shared", "split"):
        params = ["--", "250"] + (["split"] if mode == "split" else [])
        result = execute(f"cancellation-{mode}", cancellation, "--dyld-cache", args.cache, "--dyld-start",
                         "--exec-timeout-ms", "18000", *params)
        check(f"pthread-cancellation-500-cleanups-{mode}", result.returncode == 0 and
              result.stdout == "cancel joined=500 cleanup=500\n", result.stdout + result.stderr[-500:])
    main_exit = build_system_sample("NativeMainExit", "main_thread_exit.c")
    for mode, expected in (("last", 0), ("status", 23), ("fault", 134)):
        report = REPORTS / f"native-main-exit-{mode}.json"
        params = [] if mode == "last" else ["--", mode]
        result = execute(f"main-exit-{mode}", main_exit, "--dyld-cache", args.cache, "--dyld-start",
                         "--trace-kernel", "--report", report, *params)
        outcome = json.loads(report.read_text(encoding="utf-8"))["result"]
        check(f"surviving-pthread-{mode}", result.returncode == outcome["exit_code"] == expected and
              result.stdout == outcome["stdout"] == "survivor joined=73 stack=protected,reopened\n" and
              "reusable=1 protected=1" in result.stderr and
              ("brk #0x1" in (outcome["fault"] or "") if mode == "fault" else outcome["fault"] is None),
              outcome)
    signal_exit = build_system_sample("NativeSignalExit", "signal_exit.c")
    for mode, expected in (("kill", 137), ("term", 143)):
        report = REPORTS / f"native-signal-exit-{mode}.json"
        result = execute(f"signal-exit-{mode}", signal_exit, "--dyld-cache", args.cache, "--dyld-start",
                         "--report", report, "--", mode)
        outcome = json.loads(report.read_text(encoding="utf-8"))["result"]
        check(f"default-signal-action-ends-process-{mode}", result.returncode == outcome["exit_code"] == expected and
              outcome["stdout"] == "sending\n" and outcome["fault"] is None, outcome)
    # A thread request that meets the exit of its process is forgotten: the
    # status stays the one of the exit, and no fault is reported.
    workloop_exit = build_system_sample("NativeWorkloopExit", "workloop_exit.c")
    for mode, expected in (("exit", 7), ("term", 143)):
        report = REPORTS / f"native-workloop-exit-{mode}.json"
        outcomes = []
        for _ in range(3):
            result = execute(f"workloop-exit-{mode}", workloop_exit, "--dyld-cache", args.cache, "--dyld-start",
                             "--report", report, "--", mode)
            outcome = json.loads(report.read_text(encoding="utf-8"))["result"]
            outcomes.append((result.returncode, outcome["exit_code"], outcome["fault"]))
        check(f"workloop-request-during-process-exit-{mode}", outcomes == [(expected, expected, None)] * 3, outcomes)
    semwait = build_system_sample("NativeSemwait", "semwait.c")
    result = execute("semwait", semwait, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel")
    check("semwait-deadlines-atomic-signal-cancellation-and-destroy", result.returncode == 0 and
          result.stdout == "semwait relative absolute paired truncated cancel nocancel destroy\n" and
          "sys 423 " in result.stderr and "sys 334 " in result.stderr, result.stdout + result.stderr[-900:])
    workqueue = build_system_sample("NativeWorkqueue", "workqueue.c")
    result = execute("workqueue-snapshots", workqueue, "--dyld-cache", args.cache, "--dyld-start", "--", "snapshots")
    check("workqueue-thread-snapshots-during-startup", result.returncode == 0 and "callbacks=16" in result.stdout,
          result.stdout + result.stderr[-500:])
    result = execute("cooperative-workqueue", workqueue, "--dyld-cache", args.cache, "--dyld-start", "--", "cooperative")
    check("cooperative-callback-flags-count-and-qos-transitions", result.returncode == 0 and
          "cooperative callbacks=12 errors=0" in result.stdout, result.stdout + result.stderr[-700:])
    result = execute("workqueue", workqueue, "--dyld-cache", args.cache, "--dyld-start")
    check("libdispatch-global-workqueue", result.returncode == 0 and result.stdout == "jobs=16 on_main=0 timeout=0\n",
          result.stdout + result.stderr[-500:])
    result = execute("set-self-qos", workqueue, "--dyld-cache", args.cache, "--dyld-start", "--", "qos")
    check("set-self-qos-main-and-worker-transitions", result.returncode == 0 and
          result.stdout == "QoS main=utility/-3 worker=utility/-15,default/0 cooperative=EINVAL\n",
          result.stdout + result.stderr[-500:])
    explicit_qos = build_system_sample("NativeQosOverride", "qos_override.c")
    result = execute("explicit-qos", explicit_qos, "--dyld-cache", args.cache, "--dyld-start")
    check("explicit-qos-refcounts-and-blocked-waiter-order", result.returncode == 0 and
          "peak retained first=utility, last release first=default, queued=2" in result.stdout,
          result.stdout + result.stderr[-500:])
    events = build_system_sample("NativeEvents", "events.c")
    result = execute("events", events, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel")
    check("memorystatus-msl-subscription-and-deferred-delete", result.returncode == 0 and
          "filter=-14 flags=0x189 fflags=0xf0000000" in result.stderr, result.stderr[-500:])
    check("kevent-cross-thread-and-dynamic-workloop", result.returncode == 0 and
          result.stdout == "kevent: user event 42 data=23 flags=7; workloop released\n", result.stdout + result.stderr[-500:])
    result = execute("fs-events", events, "--dyld-cache", args.cache, "--dyld-start", "--", "filesystem")
    check("filesystem-subscription-deferred-delete", result.returncode == 0 and
          "initial=0 replacement=1 delete=1 final=0" in result.stdout, result.stdout + result.stderr[-500:])
    result = execute("signal-events", events, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel", "--", "signal")
    check("process-signal-counts-and-thread-wakeup", result.returncode == 0 and
          result.stdout == "signal counts=2,1 cleared=1 pthread=1\n" and "sys 37 " in result.stderr,
          result.stdout + result.stderr[-500:])
    delivery = build_system_sample("NativeSignalDelivery", "signal_delivery.c")
    result = execute("signal-delivery", delivery, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel")
    check("signal-delivery-masks-wait-and-process-knote", result.returncode == 0 and
          result.stdout == ("signal events=3\nsignals busy held receive suspend process wait pending coalesced ignored restored\n") and
          all(f"sys {num} " in result.stderr for num in (52, 184, 328, 329, 330, 410, 422)) and
          result.stderr.count("[sendsig]") == 8, result.stdout + result.stderr[-900:])
    signal_wait = build_system_sample("NativeSignalWait", "signal_wait.c")
    result = execute("signal-wait", signal_wait, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel")
    check("sigsuspend-mask-ignored-signal-and-cancellation", result.returncode == 0 and
          all(f"[sigsuspend] syscall={num} mask=0x40000000 oldmask=0x20000000" in result.stderr for num in (111, 410)) and
          result.stdout == "sigsuspend ignored=asleep cancel=joined nocancel=asleep\n", result.stdout + result.stderr[-900:])
    suspended = build_system_sample("NativeThreadSuspend", "thread_suspend.c")
    result = execute("thread-suspend", suspended, "--dyld-cache", args.cache, "--dyld-start")
    check("mach-recursive-thread-suspend-and-arm64-registers", result.returncode == 0 and
          "registers=68 x19=verified syscall-wait=held" in result.stdout, result.stdout + result.stderr[-500:])
    statistics = build_system_sample("NativeTaskStatistics", "task_statistics.c")
    result = execute("task-statistics", statistics, "--dyld-cache", args.cache, "--dyld-start")
    check("task-and-thread-statistics-exception-ports-and-file-flags", result.returncode == 0 and
          "task, threads, exception ports and file flags verified" in result.stdout, result.stdout + result.stderr[-500:])
    handlers = build_system_sample("NativeSignalHandlers", "signal_handlers.c")
    result = execute("signal-handlers", handlers, "--dyld-cache", args.cache, "--dyld-start")
    check("signal-handlers-alternate-stack-sigpipe-and-sysctl-names", result.returncode == 0 and
          "signal handlers OK" in result.stdout, result.stdout + result.stderr[-500:])
    calls = build_system_sample("NativeProcessCalls", "process_calls.c")
    with tempfile.TemporaryDirectory(prefix="process-calls-", ignore_cleanup_errors=True) as directory:
        result = execute("process-calls", calls, "--dyld-cache", args.cache, "--dyld-start", "--device-state", Path(directory) / "device")
    check("working-directory-copyfile-identity-and-proc-info-queries", result.returncode == 0 and
          "process calls OK" in result.stdout, result.stdout + result.stderr[-500:])
    for name, title, text in (("ManyThreads", "more-threads-than-the-old-cpu-limit", "many threads OK"),
                              ("AddressSpace", "file-views-and-mapping-gaps-across-threads", "address space OK"),
                              ("RandomDevice", "random-devices-read-and-write", "independent reads, flags and errors verified"),
                              ("ExtractRight", "mach-port-extract-right-and-refs", "extract right OK")):
        source = "".join("_" + c.lower() if c.isupper() else c for c in name).lstrip("_") + ".c"
        probe = build_system_sample("Native" + name, source)
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            result = execute(source[:-2].replace("_", "-"), probe, "--dyld-cache", args.cache, "--dyld-start",
                             "--device-state", Path(directory) / "device")
        check(title, result.returncode == 0 and text in result.stdout, result.stdout + result.stderr[-500:])
    owner = build_system_sample("NativeLockOwnerYield", "lock_owner_yield.c")
    result = execute("lock-owner-yield", owner, "--dyld-cache", args.cache, "--dyld-start")
    check("thread-switch-oslock-handoff-hints", result.returncode == 0 and
          "non-thread handoff hints verified" in result.stdout, result.stdout + result.stderr[-500:])
    scheduled = build_system_sample("NativeThreadScheduling", "thread_scheduling.c")
    result = execute("thread-scheduling", scheduled, "--dyld-cache", args.cache, "--dyld-start")
    check("pthread-suspended-start-and-legacy-priority-wakeup", result.returncode == 0 and
          "task category foreground, default and short buffer verified" in result.stdout and
          "first-woken=40 changed-first=45" in result.stdout and
          "thread_policy_set fixed and precedence changed-first=50" in result.stdout,
          result.stdout + result.stderr[-500:])
    check("alternate-signal-stack-and-contention-wait", result.returncode == 0 and
          "alternate stack thread isolation and microsecond contention wait verified" in result.stdout,
          result.stdout + result.stderr[-500:])
    check("thread-time-constraint-admission-and-restoration", result.returncode == 0 and
          "real-time request, normalized computation and timeshare restoration verified" in result.stdout,
          result.stdout + result.stderr[-500:])
    check("thread-switch-depresses-real-time-thread", result.returncode == 0 and
          "real-time thread depressed by thread_switch and restored to its policy" in result.stdout,
          result.stdout + result.stderr[-500:])
    shared_sync = build_system_sample("NativeSharedSync", "shared_sync.c")
    result = execute("shared-sync", shared_sync, "--dyld-cache", args.cache, "--dyld-start")
    check("process-shared-psynch-and-ulock-by-vm-object", result.returncode == 0 and
          "process-shared mutex, cond, rwlock and shared ulock meet across aliases (wake=0)" in result.stdout,
          result.stdout + result.stderr[-500:])


def synchronization(check, execute, args):
    handoff = build_system_sample("NativeHandoff", "ulock_handoff.c")
    result = execute("ulock-handoff", handoff, "--dyld-cache", args.cache, "--dyld-start",
                     "--exec-timeout-ms", "15000", "--", "16", "2000")
    check("ulock-token-handoffs-with-mach-and-kevent-sleepers",
          result.returncode == 0 and "handoffs=4000 sleepers=16 elapsed_us=" in result.stdout,
          result.stdout + result.stderr[-500:])
    result = execute("ulock-mixed", handoff, "--dyld-cache", args.cache, "--dyld-start",
                     "--exec-timeout-ms", "15000", "--", "6", "2000", "mixed")
    check("ulock-independent-handoffs-and-concurrent-port-lookups",
          result.returncode == 0 and "pairs=6 handoffs=24000 ipc=4000 elapsed_us=" in result.stdout,
          result.stdout + result.stderr[-500:])
    result = execute("ulock-contenders", handoff, "--dyld-cache", args.cache, "--dyld-start",
                     "--exec-timeout-ms", "15000", "--", "8", "3000", "contenders-ipc")
    check("ulock-one-grant-per-wake-with-concurrent-port-lookups",
          result.returncode == 0 and "contenders=8 grants=3000 ipc=18000 multi=" in result.stdout,
          result.stdout + result.stderr[-500:])
    result = execute("workloop-independent-sleepers", handoff, "--dyld-cache", args.cache, "--dyld-start",
                     "--exec-timeout-ms", "15000", "--", "48", "2000", "workloop")
    check("workloop-early-wake-receipt-delete-with-mach-and-kevent-sleepers",
          result.returncode == 0 and "workloops=2000 sleepers=48 elapsed_us=" in result.stdout,
          result.stdout + result.stderr[-500:])
    result = execute("workqueue-independent-sleepers", handoff, "--dyld-cache", args.cache, "--dyld-start",
                     "--exec-timeout-ms", "15000", "--", "48", "2000", "jobs")
    check("workqueue-single-requests-with-mach-and-kevent-sleepers",
          result.returncode == 0 and "jobs=2000 sleepers=48 elapsed_us=" in result.stdout,
          result.stdout + result.stderr[-500:])
    adaptive = build_system_sample("NativeAdaptive", "ulock_adaptive.c")
    result = execute("ulock-adaptive", adaptive, "--dyld-cache", args.cache, "--dyld-start",
                     "--exec-timeout-ms", "15000")
    check("ulock-adaptive-compare-before-opcode-and-unfair-contention",
          result.returncode == 0 and "adaptive compare, opcode conflict, target and 60000 unfair increments verified"
          in result.stdout, result.stdout + result.stderr[-500:])
    spin = build_system_sample("NativeSpin", "ulock_spin.c")
    result = execute("ulock-spin", spin, "--dyld-cache", args.cache, "--dyld-start",
                     "--exec-timeout-ms", "20000", "--", "6", "50000", "16", "1")
    check("ulock-adaptive-owner-lifetime-and-contention",
          result.returncode == 0 and "threads=6 total=300000 work=16 options=50000 " in result.stdout and
          "state=3d95f89c owners verified" in result.stdout, result.stdout + result.stderr[-500:])
    owner = build_system_sample("NativeOwner", "ulock_owner.c")
    result = execute("ulock-owner-right", owner, "--dyld-cache", args.cache, "--dyld-start",
                     "--exec-timeout-ms", "15000", "--", "2", "2000")
    check("ulock-unfair-compare-and-live-owner-send-right-loss",
          result.returncode == 0 and "owner live right revoked, mismatch=20000 ipc=4000 elapsed_us=" in result.stdout,
          result.stdout + result.stderr[-500:])
    result = execute("ulock-owner-rotation", owner, "--dyld-cache", args.cache, "--dyld-start",
                     "--exec-timeout-ms", "15000", "--", "6", "6000", "rotate")
    check("ulock-rotating-live-owners-and-selective-revocation",
          result.returncode == 0 and "rotating owners=48 revoked=24 waits=6000 ipc=36000 elapsed_us=" in result.stdout,
          result.stdout + result.stderr[-500:])
    control = build_system_sample("NativeThreadControl", "thread_control.c")
    result = execute("thread-control", control, "--dyld-cache", args.cache, "--dyld-start",
                     "--exec-timeout-ms", "15000")
    check("thread-control-send-lifetime-and-notifications",
          result.returncode == 0 and "thread control: destroy, self, task_threads, move, deleted=1 dead=1 refs=2"
          in result.stdout, result.stdout + result.stderr[-500:])
    retire_server = build_system_sample("NativeRetireServer", "ulock_peer.c", "-DPEER_RETIRE")
    retire_client = build_system_sample("NativeRetireClient", "ulock_peer.c", "-DPEER_RETIRE")
    with tempfile.TemporaryDirectory(prefix="ipa-thread-retire-") as directory:
        path = Path(directory) / "run.json"
        result = execute("thread-retire", retire_server, "--client-app", retire_client, "--dyld-cache", args.cache,
                         "--dyld-start", "--device-state", Path(directory) / "device",
                         "--exec-timeout-ms", "15000", "--report", path, "--", "serve")
        pair = json.loads(path.read_bytes()) if path.exists() else {}
    check("thread-control-foreign-holder-after-last-local-send-lost",
          result.returncode == 0 and pair.get("server_stopped_by_host") is False and
          all(pair[role]["exit_code"] == 0 and not pair[role]["fault"] for role in ("server", "client")) and
          "foreign thread survived local deletion and died on exit with two refs" in pair["server"]["stdout"] and
          "peer wait=-105 adaptive=-105 target=-3" in pair["server"]["stdout"] and
          "peer acknowledged" in pair["client"]["stdout"], pair or result.stderr[-500:])
    peer_server = build_system_sample("NativeUlockServer", "ulock_peer.c")
    peer_client = build_system_sample("NativeUlockClient", "ulock_peer.c")
    with tempfile.TemporaryDirectory(prefix="ipa-ulock-peer-") as directory:
        path = Path(directory) / "run.json"
        result = execute("ulock-peer", peer_server, "--client-app", peer_client, "--dyld-cache", args.cache,
                         "--dyld-start", "--device-state", Path(directory) / "device",
                         "--exec-timeout-ms", "15000", "--report", path, "--", "serve")
        pair = json.loads(path.read_bytes()) if path.exists() else {}
    check("ulock-foreign-thread-owner-and-target-rejected",
          result.returncode == 0 and pair.get("server_stopped_by_host") is False and
          all(pair[role]["exit_code"] == 0 and not pair[role]["fault"] for role in ("server", "client")) and
          "peer wait=-105 adaptive=-105 target=-3" in pair["server"]["stdout"] and
          "peer acknowledged" in pair["client"]["stdout"], pair or result.stderr[-500:])
    dispatch_ipc = build_system_sample("NativeDispatchSocket", "dispatch_socket_ipc.c")
    result = execute("dispatch-socket-ipc", dispatch_ipc, "--dyld-cache", args.cache, "--dyld-start",
                     "--network", "--exec-timeout-ms", "21000", "--", "24", "2000")
    check("dispatch-socket-reads-before-and-after-mach-traffic",
          result.returncode == 0 and "mach=2000 sockets=24 reads=48 elapsed_us=" in result.stdout,
          result.stdout + result.stderr[-600:])
    scan = build_system_sample("NativeKqueueScan", "kqueue_scan.c")
    result = execute("kqueue-blocked-scan", scan, "--dyld-cache", args.cache, "--dyld-start",
                     "--network", "--exec-timeout-ms", "24000", "--", "24", "3000")
    check("kqueue-blocked-socket-late-port-set-nested-and-drain",
          result.returncode == 0 and
          "blocked sockets=24 mach=3000 read=Z set=9111 nested=9112 timeout close elapsed_us=" in result.stdout,
          result.stdout + result.stderr[-600:])
    result = execute("kqueue-network-and-pipes", scan, "--dyld-cache", args.cache, "--dyld-start",
                     "--network", "--exec-timeout-ms", "24000", "--", "24", "500", "network")
    check("kqueue-blocked-pipes-after-network-posts-late-socket-nested-and-eof",
          result.returncode == 0 and
          "blocked pipes=24 network=500 read=A nested=B EOF verified elapsed_us=" in result.stdout,
          result.stdout + result.stderr[-600:])
    result = execute("kqueue-idle-and-datagrams", scan, "--dyld-cache", args.cache, "--dyld-start",
                     "--network", "--exec-timeout-ms", "24000", "--", "24", "500", "idle")
    check("kqueue-stream-write-after-read-scan-eof-and-udp-record-length",
          result.returncode == 0 and
          "idle read scans=500 sockets=24 write reply, EOF with data verified" in result.stdout and
          "empty UDP, one byte, queued records, peek and SO_NREAD verified" in result.stdout,
          result.stdout + result.stderr[-600:])
    socket_changes = build_system_sample("NativeKqueueSocketChange", "kqueue_socket_change.c")
    result = execute("kqueue-socket-changes", socket_changes, "--dyld-cache", args.cache, "--dyld-start",
                     "--network", "--exec-timeout-ms", "21000", "--", "24", "500")
    check("kqueue-tcp-low-water-clear-nested-eof-after-registrations",
          result.returncode == 0 and "rounds=500 sockets=24 user_us=" in result.stdout and
          "verified" in result.stdout, result.stdout + result.stderr[-600:])
    blocked_queue = build_system_sample("NativeWorkqueueBlocked", "workqueue_blocked.c")
    result = execute("workqueue-blocked", blocked_queue, "--dyld-cache", args.cache, "--dyld-start")
    check("constrained-workqueue-ignores-blocked-threads", result.returncode == 0 and
          "constrained workqueue ran" in result.stdout and "and one more past ncpu=" in result.stdout,
          result.stdout + result.stderr[-500:])
    idle = build_system_sample("NativeWorkqueueIdle", "workqueue_idle.c")

    def parked_workers():
        result = execute("workqueue-idle", idle, "--dyld-cache", args.cache, "--dyld-start")
        passed = result.returncode == 0 and "idle workers ended and new ones ran" in result.stdout
        # workqueue_idle.c starts six. Early retirement, a missing destructor
        # or a live thread after its destructor is a functional failure.
        match = re.search(r"early=0 ended=5 after ([\d.]+) s, threads (\d+) to (\d+)", result.stdout)
        late = (result.returncode == 2 and match and float(match[1]) >= 9 and int(match[2]) - int(match[3]) >= 5)
        return passed or late, passed, result.stdout + result.stderr[-900:]
    check.measure("idle-workqueue-threads-end-after-five-seconds", parked_workers)

    limit = build_system_sample("NativeWorkqueueLimit", "workqueue_limit.c")
    result = execute("workqueue-limit", limit, "--dyld-cache", args.cache, "--dyld-start")
    check("constrained-workqueue-runs-64-blocked-threads", result.returncode == 0 and
          "constrained started=64 held=1 overcommit=1 released=1" in result.stdout, result.stdout + result.stderr[-500:])
    limits = build_system_sample("NativeKernelLimits", "kernel_limits.c")
    for part, expected in {"descriptors": "descriptors: 2000 open, last 10239", "memory": "parts below the shared region",
                           "files": "files: 2560 MiB shared and coherent",
                           "local": "local: 40000 bytes past", "udp": "connected socket only, kept 500 of 500"}.items():
        result = execute("kernel-limits-" + part, limits, "--dyld-cache", args.cache, "--dyld-start", "--", part)
        check("kernel-limits-" + part, result.returncode == 0 and expected in result.stdout,
              result.stdout + result.stderr[-500:])
    contention = build_system_sample("NativeWorkqueueContention", "workqueue_contention.c")
    for wait2 in (0, 1):
        for data in (0, 1):
            label = f"workqueue-ulock-{'wait2' if wait2 else 'wait'}-{'contention' if data else 'blocking'}"
            result = execute(label, contention, "--dyld-cache", args.cache, "--dyld-start",
                             "--exec-timeout-ms", "15000", "--", str(data), str(wait2))
            check(label, result.returncode == 0 and "workqueue contention accounting verified" in result.stdout and
                  f"wait2={wait2} contention={data} before={1-data} after=1 " in result.stdout,
                  result.stdout + result.stderr[-500:])


def descriptors(check, execute, args):
    indirect_link = build_system_sample("NativeIndirectLink", "indirect_link.c")
    with tempfile.TemporaryDirectory() as directory:
        result = execute("indirect-link", indirect_link, "--dyld-cache", args.cache, "--dyld-start", "--device-state", directory)
    check("indirect-syscall-link-errors-and-old-statfs", result.returncode == 0 and
          "indirect pid=1 pread=1/x link absent=2 system=30 dir=1 exists=17 parent=2 flags=22" in result.stdout and
          "old statfs size=336 root=1 data=1 missing=2" in result.stdout and
          "work interval create=1 short=22 unjoin=0 join=22 notify=22 unknown=45" in result.stdout and
          "work interval ca=0 id>0=1 flags=0x30000000 busy=37 notify=0 start=0 inst=0 finish=0 destroy=0/22 "
          "ca_again=37 nogroup=22 group=0 id2>id=1 leave=0" in result.stdout,
          result.stdout + result.stderr[-500:])
    with tempfile.TemporaryDirectory() as directory:
        kept = execute("hard-link-keep", indirect_link, "--dyld-cache", args.cache, "--dyld-start", "--device-state", directory,
                       "--", "keep")
        checked = execute("hard-link-check", indirect_link, "--dyld-cache", args.cache, "--dyld-start", "--device-state", directory,
                          "--", "check")
    check("data-volume-hard-links-persist", kept.returncode == 0 and checked.returncode == 0 and
          "hard link keep ino=1 nlink=2 size=5" in kept.stdout and
          "hard link check ino=1 nlink=2 after_unlink=1 text=kept!" in checked.stdout,
          kept.stdout + kept.stderr[-300:] + checked.stdout + checked.stderr[-500:])
    # The way CFPreferences saves a file: a new temporary file renamed over the
    # old name through a directory descriptor; each run reads the last one's.
    with tempfile.TemporaryDirectory() as directory:
        rounds = [execute("replace-" + str(n), indirect_link, "--dyld-cache", args.cache, "--dyld-start", "--device-state",
                          directory, "--", "replace" + str(n)) for n in (1, 2, 3)]
    check("data-volume-rename-over-existing-persists", all(r.returncode == 0 for r in rounds) and
          [re.search(r"^replace \d read=(\S+)$", r.stdout, re.M) and re.search(r"^replace \d read=(\S+)$", r.stdout, re.M).group(1)
           for r in rounds] == ["none", "round1", "round2"], [r.stdout[-200:] + r.stderr[-300:] for r in rounds])
    hardware = build_system_sample("NativeHardwareSysctl", "hardware_sysctl.c")
    result = execute("hardware-sysctl", hardware, "--dyld-cache", args.cache, "--dyld-start")
    check("hardware-sysctls-and-names-the-phone-lacks", result.returncode == 0 and
          "hardware sysctls verified" in result.stdout, result.stdout + result.stderr[-600:])
    sysctl_walk = build_system_sample("NativeSysctlWalk", "sysctl_walk.c")
    result = execute("sysctl-walk", sysctl_walk, "--dyld-cache", args.cache, "--dyld-start")
    check("sysctl-next-name-oidfmt-walk-registered-tree", result.returncode == 0 and
          "sysctl walk: first=kern.ostype kern=1 leaves>100=1 readable>80=1 failed=1 "
          "last=security.mac.amfi.trust_cache_interface kind=0x81e00003 fmt=A short=-1/12/3 node=-1/2" in result.stdout,
          result.stdout + result.stderr[-600:])
    bsd_info =build_system_sample("NativeProcessBsdInfo", "process_bsd_info.c")
    result = execute("process-bsd-info", bsd_info, "--dyld-cache", args.cache, "--dyld-start")
    check("proc-bsd-info-fd-capacity", result.returncode == 0 and
          "size=136 names=15/20 fd-capacity=25/50/50 errors=12,3,14 rusage=464/296 fghw=1 login=mobile" in result.stdout, result.stderr[-600:])
    thread_name = build_system_sample("NativeThreadName", "thread_name.c")
    result = execute("thread-name", thread_name, "--dyld-cache", args.cache, "--dyld-start")
    check("pthread-setcontrol-name", result.returncode == 0 and
          "pthread names main=63 worker=6 cleared=0 errors=63,22,14" in result.stdout, result.stderr[-1200:])
    addsigs = build_system_sample("NativeAddSigs", "addsigs.c")
    for mode, expected in (("invalid", "copyin limit malformed and unlisted ad hoc EPERM"),
                           ("lifetime", "trusted mismatched file offsets overlap duplicate reopen write inactive")):
        result = execute("addsigs-" + mode, addsigs, "--dyld-cache", args.cache, "--dyld-start", "--", mode)
        check("fcntl-detached-signature-" + mode, result.returncode == 0 and "addsigs: " + expected in result.stdout,
              result.stdout + result.stderr[-1000:])
    fdlist = build_system_sample("NativeProcessFdlist", "process_fdlist.c")
    result = execute("process-fdlist", fdlist, "--dyld-cache", args.cache, "--dyld-start")
    check("proc-pidinfo-open-descriptors", result.returncode == 0 and
          "fdlist: capacity+20 sorted hole alias vnode socket queue pipe short faults" in result.stdout,
          result.stdout + result.stderr[-1000:])
    initial = build_system_sample("NativeTaskInitialState", "task_initial_state.c")
    result = execute("task-initial-state", initial, "--dyld-cache", args.cache, "--dyld-start")
    check("task-get-initial-state", result.returncode == 0 and
          "task_get_state: initial 130 words, short long wrong-flavor rejected" in result.stdout,
          result.stdout + result.stderr[-1000:])
    serial = build_system_sample("NativeSerialConsole", "serial_console.c")
    result = execute("serial-console", serial, "--dyld-cache", args.cache, "--dyld-start")
    check("hardware-serial-console-mode", result.returncode == 0 and
          "serialdebugmode: no boot args, read-only int 0" in result.stdout, result.stdout + result.stderr[-1000:])
    version = build_system_sample("NativeHostVersion", "host_version.c")
    result = execute("host-kernel-version", version, "--dyld-cache", args.cache, "--dyld-start")
    check("host-kernel-version-sysctl", result.returncode == 0 and
          "host_kernel_version matches kern.version including NUL" in result.stdout, result.stdout + result.stderr[-1000:])
    flags_app = build_system_sample("NativeInterfaceFlags", "interface_flags.c", "-DCHECK_MTU")
    for tag, extra, text in (("offline", (), "ifflags offline ENXIO"),
                             ("online", ("--network", "--", "online"), "ifflags match getifaddrs")):
        result = execute("ifflags-" + tag, flags_app, "--dyld-cache", args.cache, "--dyld-start", *extra)
        check("socket-interface-flags-" + tag, result.returncode == 0 and text in result.stdout,
              result.stdout + result.stderr[-600:])
    route = build_system_sample("NativeRouteSocket", "route_socket.c")
    result = execute("route-socket", route, "--dyld-cache", args.cache, "--dyld-start")
    check("route-socket-attach", result.returncode == 0 and
          "routing socket: peer, loopback, buffers, readiness and close" in result.stdout, result.stdout + result.stderr[-1000:])
    get_route = build_system_sample("NativeRouteGet", "route_get.c")
    for mode, extra, expected in (("offline", (), "offline loopback"), ("online", ("--network", "--", "online"), "online dump")):
        result = execute("route-get-" + mode, get_route, "--dyld-cache", args.cache, "--dyld-start", *extra)
        check("route-get-" + mode, result.returncode == 0 and
              f"route get: {expected} and delivery" in result.stdout, result.stdout + result.stderr[-1000:])


def mach(check, execute, args):
    malformed = build_system_sample("NativeBootstrapMalformed", "bootstrap_malformed.c")
    result = execute("bootstrap-malformed", malformed, "--dyld-cache", args.cache, "--dyld-start")
    check("bootstrap-malformed-pipe-send-once", result.returncode == 0 and all(
          f"{receiver}: four single send-once notifications id=71 size=24 bits=1200" in result.stdout
          for receiver in ("libxpc", "bootstrap")), result.stdout + result.stderr[-1000:])
    demux = build_system_sample("NativeBootstrapDemux", "bootstrap_demux.c")
    result = execute("bootstrap-demux", demux, "--dyld-cache", args.cache, "--dyld-start")
    check("launchd-invalid-pipe-route", result.returncode == 0 and
          "missing subsystem, missing routine, invalid subsystem all EIO without reply" in result.stdout,
          result.stdout + result.stderr[-1000:])
    send_possible = build_system_sample("NativeSendPossible", "send_possible.c")
    result = execute("send-possible", send_possible, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel")
    check("send-possible-notifications", result.returncode == 0 and
          "immediate=66 delayed=66 replaced=1001 cancelled=1002 dead=72 refs=2 deleted=65" in result.stdout,
          result.stderr[-1200:])
    mach_events = build_system_sample("NativeMachEvents", "mach_events.c")
    peek = execute("port-peek", mach_events, "--dyld-cache", args.cache, "--dyld-start", "--", "port-peek")
    check("mach-port-peek-sender-sequence-and-fifo", peek.returncode == 0 and
          "port peek verified empty queue, sequence, kernel header size, sender audit and FIFO receive" in peek.stdout,
          peek.stdout + peek.stderr[-500:])
    result = execute("port-set-order", mach_events, "--dyld-cache", args.cache, "--dyld-start", "--", "port-set-order")
    check("independent-port-set-ready-order", result.returncode == 0 and
          "both sources in independent ready order" in result.stdout, result.stdout + result.stderr[-400:])
    limits = build_system_sample("NativePortLimits", "port_limits.c")
    result = execute("port-limits", limits, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel")
    check("mach-port-queue-limits-timeout-and-wakeup", result.returncode == 0 and
          result.stdout == "qlimit default=5 construct=2 reduced=1 send-once=13 delivered=14,15 pseudo-copyout=17\n" and
          "msgh_id=3218 -> x0=0" in result.stderr, result.stdout + result.stderr[-600:])
    guards = build_system_sample("NativePortGuards", "port_guards.c")
    result = execute("port-guards", guards, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel")
    check("mach-port-guard-lifetime", result.returncode == 0 and
          result.stdout == "port guard strict=hidden zero=replaced nonstrict=updated destruct=matched\n",
          result.stdout + result.stderr[-600:])
    for action, flavor in (("destroy", 1), ("underflow", 1), ("mod-refs", 2), ("zero", 2),
                           ("set-context", 4), ("unguarded", 8), ("mismatch", 16)):
        result = execute("port-guard-" + action, guards, "--dyld-cache", args.cache, "--dyld-start", "--", action)
        subcode = "0" if action in ("unguarded", "zero") else "0x73746174656b6579"
        check("mach-port-guard-" + action, result.returncode == 134 and
              f"EXC_GUARD MACH_PORT flavor={flavor} " in result.stderr and f"subcode={subcode}\n" in result.stderr,
              result.stderr[-1100:])
    result = execute("mach-events", mach_events, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel")
    check("machport-pset-peek-large-retry-trailer-and-eof", result.returncode == 0 and
          result.stdout == "machport peek=87 retry=314159 seqno=0 eof=1\n", result.stdout + result.stderr[-500:])
    result = execute("mach-strict-receive", mach_events, "--dyld-cache", args.cache, "--dyld-start", "--", "strict")
    check("machport-strict-receive-and-send-once-reply", result.returncode == 0 and
          result.stdout == "strict receive request=49 reply=50 voucher=null\n", result.stdout + result.stderr[-600:])
    result = execute("mach-bank-voucher", mach_events, "--dyld-cache", args.cache, "--dyld-start", "--", "bank-voucher")
    check("machport-bank-voucher-redeem-and-opt-out", result.returncode == 0 and
          result.stdout == "strict receive request=49 reply=50 voucher=bank\n", result.stdout + result.stderr[-950:])
    bound = build_system_sample("NativeBoundEvents", "bound_events.c")
    legacy = build_system_sample("NativeLegacyKevent", "legacy_kevent.c")
    result = execute("legacy-kevent", legacy, "--dyld-cache", args.cache, "--dyld-start")
    check("legacy-kevent-lp64-receipts-timeout-and-abi", result.returncode == 0 and
          "kevent64 extension words, receipts, delivery and mixed ABI verified" in result.stdout and
          "deadlines and ABI isolation verified" in result.stdout, result.stdout + result.stderr[-500:])
    sets = build_system_sample("NativePortSets", "port_sets.c")
    result = execute("port-sets", sets, "--dyld-cache", args.cache, "--dyld-start")
    check("mach-port-names-match-right-types", result.returncode == 0 and
          "port name and type arrays matched three live rights" in result.stdout, result.stdout + result.stderr[-500:])
    check("mach-receive-right-in-multiple-port-sets", result.returncode == 0 and
          "two sets share one queue" in result.stdout, result.stdout + result.stderr[-500:])
    owner_app = build_system_sample("NativeWorkloopOwner", "workloop_owner.c")
    result = execute("workloop-owner", owner_app, "--dyld-cache", args.cache, "--dyld-start")
    check("workloop-owner-discovery-and-deferred-delivery", result.returncode == 0 and
          "invalid=105 other-release=0 stale=70 deferred=1" in result.stdout,
          result.stdout + result.stderr[-500:])
    result = execute("sync-workloop", bound, "--dyld-cache", args.cache, "--dyld-start", "--", "sync")
    check("workloop-sync-wait-wake-delete", result.returncode == 0 and
          "workloop sync early=1 blocked=2 duplicate=EXDEV wake=1 delete=1" in result.stdout,
          result.stdout + result.stderr[-600:])
    lifetime = build_system_sample("NativeWorkloopLifetime", "workloop_sync_wait_lifetime.c")
    result = execute("workloop-lifetime", lifetime, "--dyld-cache", args.cache, "--dyld-start")
    check("workloop-retained-through-sync-receipt-and-released", result.returncode == 0 and
          "iterations=256 missing-before-receipt=0" in result.stdout, result.stdout + result.stderr[-600:])
    result = execute("bound-events", bound, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel")
    check("bound-workloop-delivers-and-redrives", result.returncode == 0 and
          result.stdout == "workloop id=71 events=3 errors=0\n" and "sys 368 (100 " in result.stderr,
          result.stdout + result.stderr[-500:])
    once = build_system_sample("NativeOnce", "quiescent_once.c", "-fblocks")
    result = execute("quiescent-once", once, "--dyld-cache", args.cache, "--dyld-start",
                     "--exec-timeout-ms", "8000")
    marker = re.search(r"once generation=(\d+)\.\.(\d+) marker=([0-9a-f]+)\.\.ffffffffffffffff "
                       r"initialized=257 calls=1024000 ticks=(\d+)", result.stdout)
    check("quiescent-counter-dispatch-once-concurrent-publish-and-completion", result.returncode == 0 and
          marker is not None and int(marker[2]) - int(marker[1]) >= 5 and int(marker[3], 16) & 3 == 2 and
          int(marker[4]) > 0 and "checkin interval=5000 kind=c0e00002 short=ENOMEM write=EPERM" in result.stdout,
          result.stdout + result.stderr[-600:])
    result = execute("quiescent-wake", once, "--dyld-cache", args.cache, "--dyld-start",
                     "--exec-timeout-ms", "12000", "--", "wake")
    check("quiescent-counter-idle-resume-and-bound-user-loop", result.returncode == 0 and
          "checkin wake cycles=8" in result.stdout, result.stdout + result.stderr[-600:])
    timer = build_system_sample("NativeDispatchTimer", "dispatch_timer.c")
    absolute = build_system_sample("NativeCalendarTimers", "calendar_timers.c")
    result = execute("calendar-timers", absolute, "--dyld-cache", args.cache, "--dyld-start")
    check("calendar-absolute-deadlines-and-continuous-leeway", result.returncode == 0 and
          "overflow and one-shot verified" in result.stdout and
          "background and critical Mach deadlines verified" in result.stdout, result.stdout + result.stderr[-500:])
    timeout_report = REPORTS / "native-exec-timeout.json"
    result = execute("guest-exec-timeout", absolute, "--dyld-cache", args.cache, "--dyld-start",
                     "--exec-timeout-ms", "10", "--report", timeout_report)
    timed = json.loads(timeout_report.read_text(encoding="utf8"))["result"]
    check("guest-time-limit-preserves-stopped-main-stack", result.returncode == 124 and timed["exit_code"] == 124
          and timed["main_backtrace"] and not timed["fault"], result.stderr[-700:])
    report = REPORTS / "native-dispatch-armed.json"
    result = execute("workloop-request", bound, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel",
                     "--", "request")
    check("workloop-thread-request-debounce-and-delivery", result.returncode == 0 and
          result.stdout == "workloop request events=1 errors=0\n" and "filter=-17" in result.stderr,
          result.stdout + result.stderr[-500:])
    result = execute("dispatch-armed", timer, "--dyld-cache", args.cache, "--dyld-start",
                     "--trace-kernel", "--report", report, "--", "armed")
    delivery = re.findall(r"\[timer\] ident=\d+ deadline=(\d+) delivered=(\d+)", result.stderr)
    check("libdispatch-armed-timer-fires-once-after-deadline", result.returncode == 0 and
          result.stdout == "timer fired=1 on_main=0\n" and "filter=-7 flags=0x15 fflags=0x118" in result.stderr
          and len(delivery) == 1 and int(delivery[0][1]) >= int(delivery[0][0])
          and json.loads(report.read_text(encoding="utf-8"))["result"]["fault"] is None,
          result.stdout + str(delivery) + result.stderr[-400:])


def ipc(check, execute, args):
    vectors = build_system_sample("NativeMachVectors", "mach_vectors.c")
    result = execute("mach-vectors", vectors, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel")
    check("mach-vectors-aux-lengths-retry-kevent", result.returncode == 0
          and result.stdout == "vector body=1234 aux=12345678 retry=12 EOF=0 kevent=36+12\n", result.stderr[-1300:])
    result = execute("vector-destination", vectors, "--dyld-cache", args.cache, "--dyld-start", "--", "wrong-destination")
    check("mach-vector-kobject-destination-guard", result.returncode == 134
          and "EXC_GUARD MACH_PORT flavor=3 code=0x2000000300000000 subcode=0" in result.stderr, result.stderr[-1300:])
    pd = build_system_sample("NativePortDestroyed", "port_destroyed.c")
    result = execute("port-destroyed", pd, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel")
    check("port-destroyed-notification-returns-receiver", result.returncode == 0
          and result.stdout == "port-destroyed id=69 receive restored queued=401 context=0\n"
          and "[port-notify]" in result.stderr, result.stderr[-1200:])
    for mode, reason in (("circular", "circular send"), ("short", "short receive")):
        result = execute("receive-right-" + mode, pd, "--dyld-cache", args.cache, "--dyld-start", "--", mode)
        check("receive-right-cleanup-" + mode, result.returncode == 0
              and result.stdout == f"{reason} dropped; backup recovered receiver\n", result.stdout + result.stderr[-1000:])
    server = build_system_sample("NativePortServer", "bootstrap_pair.c")
    no_senders = build_system_sample("NativeNoSenders", "no_senders.c")
    result = execute("no-senders", no_senders, "--dyld-cache", args.cache, "--dyld-start")
    check("no-senders-urefs-in-transit-count-and-cancel", result.returncode == 0 and
          result.stdout == "no senders counts=0,1,2 destination and descriptor retained; replace,cancel,destroy=71\n",
          result.stdout + result.stderr[-600:])
    xpc = build_system_sample("NativeXpcPair", "xpc_pair.c", "-fblocks")
    xpc_report = REPORTS / "native-xpc-pair.json"
    result = execute("xpc-pair", xpc, "--client-app", xpc, "--dyld-cache", args.cache, "--dyld-start",
                     "--launchd-service", "dev.ipaworkbench.xpc-pair", "--report", xpc_report, "--", "serve")
    xpc_pair = json.loads(xpc_report.read_text(encoding="utf-8"))
    peer = re.fullmatch(r"server pid=(\d+) received 41\n", xpc_pair["server"]["stdout"])
    check("real-libxpc-synchronous-dictionary-reply", result.returncode == 0 and bool(peer)
          and xpc_pair["client"]["stdout"] == f"client received 42 peer={peer[1]}\n"
          and all(xpc_pair[role]["exit_code"] == 0 and not xpc_pair[role]["fault"] for role in ("server", "client")),
          xpc_pair)
    client = build_system_sample("NativePortClient", "bootstrap_pair.c")
    boot_session = build_system_sample("NativeBootSession", "boot_session.c", "-fblocks")
    boot_report = REPORTS / "native-boot-session-pair.json"
    result = execute("boot-session-pair", boot_session, "--client-app", boot_session,
                     "--dyld-cache", args.cache, "--dyld-start", "--launchd-service",
                     "dev.ipaworkbench.boot-session", "--report", boot_report, "--", "serve")
    boot_pair = json.loads(boot_report.read_text(encoding="utf-8"))
    check("boot-session-and-sandbox-sentinel-mib-errors-and-shared-task-identity", result.returncode == 0 and
          all(boot_pair[role]["exit_code"] == 0 and not boot_pair[role]["fault"] for role in ("server", "client"))
          and boot_pair["server"]["stdout"] == "boot session: server matched client\n"
          and boot_pair["client"]["stdout"] ==
          "boot session and sandbox sentinel: format, MIB, errors and two-task identity verified\n", boot_pair)
    boot_values = [execute("boot-session-new-" + str(i), boot_session, "--dyld-cache", args.cache,
                           "--dyld-start", "--", "emit") for i in range(2)]
    check("boot-session-and-sandbox-sentinel-change-across-virtual-boots", all(value.returncode == 0 and
          re.fullmatch(r"[0-9A-F]{8}-[0-9A-F]{4}-4[0-9A-F]{3}-[89AB][0-9A-F]{3}-[0-9A-F]{12}\n\.sb-[0-9a-f]{8}\n", value.stdout)
          for value in boot_values) and all(a != b for a, b in
          zip(boot_values[0].stdout.splitlines(), boot_values[1].stdout.splitlines())),
          "separate boot domains produce distinct RFC 4122 UUIDs and sandbox sentinels")
    report = REPORTS / "native-bootstrap-pair.json"
    result = execute("bootstrap-pair", server, "--client-app", client, "--dyld-cache", args.cache,
                     "--dyld-start", "--report", report, "--", "serve")
    pair = json.loads(report.read_text(encoding="utf-8"))
    server_line = re.fullmatch(r"server pid=(\d+) peer=(\d+) receive=(\d+) reply consumed\n", pair["server"]["stdout"])
    client_line = re.fullmatch(r"client pid=(\d+) peer=(\d+) send=(\d+) service gone\n", pair["client"]["stdout"])
    check("two-task-bootstrap-rights-audit-and-bank-attribution", result.returncode == 0 and not pair["server_stopped_by_host"]
          and all(pair[role]["exit_code"] == 0 and not pair[role]["fault"] for role in ("server", "client"))
          and bool(server_line and client_line and server_line[1] == client_line[2] and server_line[2] == client_line[1]
                   and server_line[1] != client_line[1] and server_line[3] != client_line[3]), pair)
    task_token = build_system_sample("NativeTaskIdentityToken", "task_identity_token.c")
    with tempfile.TemporaryDirectory(prefix="ipa-task-token-") as directory:
        result = execute("task-identity-token", task_token, "--dyld-cache", args.cache,
                         "--dyld-start", "--device-state", directory)
    check("task-identity-token-creation-transit-reply-discard-and-failed-copyin", result.returncode == 0 and
          "task identity token: creation, transit, reply discard and failed copyin preserve rights and names"
          in result.stdout, result.stdout + result.stderr[-800:])
    semaphore_transfer = build_system_sample("NativeSemaphoreTransfer", "semaphore_transfer.c")
    with tempfile.TemporaryDirectory(prefix="ipa-semaphore-transfer-") as directory:
        result = execute("semaphore-transfer", semaphore_transfer, "--dyld-cache", args.cache,
                         "--dyld-start", "--device-state", directory)
    check("semaphore-copy-move-destroy-and-wait-object-lifetime", result.returncode == 0 and
          "semaphore transfer: transfer, destroy and blocked last-send lifetime verified"
          in result.stdout, result.stdout + result.stderr[-800:])
    semaphore_server = build_system_sample("NativeSemaphoreServer", "semaphore_pair.c")
    semaphore_client = build_system_sample("NativeSemaphoreClient", "semaphore_pair.c")
    report = REPORTS / "native-semaphore-pair.json"
    with tempfile.TemporaryDirectory(prefix="ipa-semaphore-pair-") as directory:
        result = execute("semaphore-pair", semaphore_server, "--client-app", semaphore_client,
                         "--dyld-cache", args.cache, "--dyld-start", "--device-state", directory,
                         "--report", report, "--", "serve")
    semaphore_pair = json.loads(report.read_text(encoding="utf-8"))
    check("semaphore-cross-task-nonowner-destroy-and-owner-exit", result.returncode == 0 and
          not semaphore_pair["server_stopped_by_host"] and
          all(semaphore_pair[role]["exit_code"] == 0 and not semaphore_pair[role]["fault"]
              for role in ("server", "client")) and
          "semaphore pair: cross-task rights, nonowner destroy and owner-exit lifetime verified"
          in semaphore_pair["client"]["stdout"], semaphore_pair)
    memory_entry = build_system_sample("NativeMemoryEntryShare", "memory_entry_share.c")
    with tempfile.TemporaryDirectory(prefix="ipa-memory-entry-") as directory:
        result = execute("memory-entry-share", memory_entry, "--dyld-cache", args.cache,
                         "--dyld-start", "--device-state", directory)
    check("memory-entry-data-offset-mask-errors-and-port-only-lifetime", result.returncode == 0 and
          "memory entry share: XNU size, mask, error-order and port-only lifetime boundaries verified"
          in result.stdout, result.stdout + result.stderr[-800:])
    memory_mig = build_system_sample("NativeMemoryEntryMig", "memory_entry_mig.c")
    with tempfile.TemporaryDirectory(prefix="ipa-memory-entry-mig-") as directory:
        result = execute("memory-entry-mig", memory_mig, "--dyld-cache", args.cache,
                         "--dyld-start", "--device-state", directory)
    check("memory-entry-malformed-mig-request-releases-input-rights", result.returncode == 0 and
          "memory entry MIG: malformed request refs verified" in result.stdout,
          result.stdout + result.stderr[-800:])
    check("memory-entry-single-object-ignores-purgeable-and-cache-mode", result.returncode == 0 and
          "single object with purgeable and write-combine flags shares pages" in result.stdout,
          result.stdout + result.stderr[-800:])
    port_destroy_mig = build_system_sample("NativePortDestroyMig", "port_destroy_mig.c")
    with tempfile.TemporaryDirectory(prefix="ipa-destroy-mig-") as directory:
        result = execute("port-destroy-mig", port_destroy_mig, "--dyld-cache", args.cache,
                         "--dyld-start", "--device-state", directory)
        check("port-destroy-mig-all-rights-notifications-and-backup", result.returncode == 0 and
              "port destroy MIG: all urefs, malformed request, sets, notifications, dead names and backup verified"
              in result.stdout, result.stdout + result.stderr[-800:])
        result = execute("port-destroy-mig-guard", port_destroy_mig, "--dyld-cache", args.cache,
                         "--dyld-start", "--device-state", directory, "--", "guard")
        check("port-destroy-mig-nonzero-guard-stops", result.returncode == 134 and
              "EXC_GUARD MACH_PORT flavor=1" in result.stderr, result.stderr[-800:])
    memory_concurrent = build_system_sample("NativeMemoryEntryConcurrent", "memory_entry_concurrent.c")
    with tempfile.TemporaryDirectory(prefix="ipa-memory-entry-concurrent-") as directory:
        result = execute("memory-entry-concurrent", memory_concurrent, "--dyld-cache", args.cache,
                         "--dyld-start", "--device-state", directory)
    check("memory-entry-jit-concurrent-export-and-empty", result.returncode == 0 and
          "memory entry concurrent: JIT export writes and concurrent EMPTY aliases verified"
          in result.stdout, result.stdout + result.stderr[-800:])
    ledger = build_system_sample("NativeTaskLedger", "task_ledger.c")
    result = execute("task-ledger", ledger, "--dyld-cache", args.cache, "--dyld-start")
    check("task-ledger", result.returncode == 0 and "task ledger verified" in result.stdout, result.stdout)
    pressure = build_system_sample("NativeVMPressure", "vm_pressure.c")
    result = execute("vm-pressure-denied", pressure, "--dyld-cache", args.cache, "--dyld-start")
    check("vm-pressure-denies-ordinary-app", result.returncode == 0 and "VM pressure denied" in result.stdout,
          result.stdout + result.stderr[-800:])
    entitle(pressure, "dev.ipaworkbench.native.nativevmpressure", {"vm-pressure-level": True})
    result = execute("vm-pressure-normal", pressure, "--dyld-cache", args.cache, "--dyld-start", "--", "entitled")
    check("vm-pressure-entitled-dispatch-level", result.returncode == 0 and "VM pressure normal" in result.stdout,
          result.stdout + result.stderr[-800:])
    memory_level = build_system_sample("NativeMemoryLevel", "memory_level.c")
    result = execute("memory-level", memory_level, "--dyld-cache", args.cache, "--dyld-start")
    check("memory-pressure-level-live-ledger-and-sysctl-errors", result.returncode == 0 and
          "MIB, widths, errors and live pressure verified" in result.stdout, result.stdout + result.stderr[-1000:])
    memory_object = build_system_sample("NativeMemoryObject", "memory_entry_object.c")
    result = execute("memory-object", memory_object, "--dyld-cache", args.cache, "--dyld-start")
    check("memory-object-subrange-clipping-protection-and-retained-lifetime", result.returncode == 0 and
          "memory object: subranges, private snapshots, live aliases, clipped size, masks and retained lifetime verified"
          in result.stdout, result.stdout + result.stderr[-1000:])
    file_entry = build_system_sample("NativeFileEntry", "memory_entry_file.c")
    result = execute("memory-entry-file", file_entry, "--dyld-cache", args.cache, "--dyld-start")
    check("memory-entry-file-alias-offset-protections-and-private-shadow", result.returncode == 0 and
          "file entry: vnode aliases, offsets, rights, truncation, private shadows and lifetime verified"
          in result.stdout, result.stdout + result.stderr[-1000:])
    overwrite = build_system_sample("NativeSharedOverwrite", "shared_overwrite.c")
    result = execute("shared-overwrite", overwrite, "--dyld-cache", args.cache, "--dyld-start")
    check("shared-overwrite-threads-overlap-permanent-and-code-invalidation", result.returncode == 0 and
          "shared overwrite: holes, offsets, limits, inheritance, overlap, threads, lifetime and code verified"
          in result.stdout, result.stdout + result.stderr[-1000:])
    access_extended = build_system_sample("NativeAccessExtended", "access_extended.c")
    result = execute("access-extended", access_extended, "--dyld-cache", args.cache, "--dyld-start")
    check("access-extended-chained-permissions-lookup-errors-and-limits", result.returncode == 0 and
          "accessx: chained permissions, mixed lookup errors, offsets, limits and copy faults verified"
          in result.stdout, result.stdout + result.stderr[-1000:])
    memory_copy = build_system_sample("NativeMemoryCopy", "memory_entry_copy.c")
    result = execute("memory-copy", memory_copy, "--dyld-cache", args.cache, "--dyld-start")
    check("memory-entry-vm-copy-snapshot-shared-and-private-mappings", result.returncode == 0 and
          "memory copy: snapshot, shared and private mappings, sizes, protections and errors verified"
          in result.stdout, result.stdout + result.stderr[-1000:])


def displays(check, execute, args, tree_settings):
    # The display pipes' AppleCLCD2 services ("IOMobileFramebuffer") come from
    # the device tree's display nodes: none without the tree, D84AP's two with
    # it (one of them external), each with its class chain, its provider node
    # and a user client for any type. The SDK's IOKit has no top-level stub.
    display_services = build_system_sample(
        "NativeDisplayServices", "display_services.c",
        str(SDK / "System/Library/Frameworks/IOKit.framework/Versions/A/IOKit.tbd"), "-framework", "CoreFoundation")
    result = execute("display-services-none", display_services, "--dyld-cache", args.cache, "--dyld-start", "--", "0",
                     no_device_tree=True)
    passed = result.returncode == 0 and "display services: 0 verified" in result.stdout
    detail = result.stdout[-200:] + result.stderr[-600:]
    if args.device_tree.is_file():
        result = execute("display-services", display_services, "--dyld-cache", args.cache, "--dyld-start",
                         "--display-settings", tree_settings, "--device-tree", args.device_tree, "--", "2")
        passed = passed and result.returncode == 0 and "display services: 2 verified" in result.stdout
        detail += result.stdout[-200:] + result.stderr[-600:]
    check("display-pipe-services-follow-the-device-tree", passed, detail)
    # The tree describes one board: given with the iPad profile (J617AP) the
    # phone's D84AP tree stops the runner; beside it, it is left out.
    if args.device_tree.is_file():
        with tempfile.TemporaryDirectory(prefix="ipa-ipad-tree-") as directory:
            ipad = Path(directory) / "settings.json"
            ipad.write_text(json.dumps({"profile": "ipad", "orientation": "landscape"}), encoding="utf-8")
            result = execute("display-services-ipad-tree", display_services, "--dyld-cache", args.cache, "--dyld-start",
                             "--display-settings", ipad, "--device-tree", args.device_tree, "--", "2")
        check("device-tree-for-another-board-than-the-profile-stops",
              result.returncode == 3 and "the device tree is for D84AP, the display profile's device is J617AP" in result.stderr,
              result.stdout[-200:] + result.stderr[-400:])
        # Same board, smaller screen (the default 390x844 profile): UIKit
        # would take the phone for one in Display Zoom. Given, it stops;
        # beside the runner it is left out, as for every default run here.
        result = execute("display-services-small-screen-tree", display_services, "--dyld-cache", args.cache,
                         "--dyld-start", "--device-tree", args.device_tree, "--", "2")
        check("device-tree-for-another-screen-than-the-profile-stops",
              result.returncode == 3 and "the device tree is for a 2796-pixel screen at 3x, the display profile's is "
                                         "2532 pixels at 3x" in result.stderr,
              result.stdout[-200:] + result.stderr[-400:])
    # scripts/extract_device_tree.py decompresses the IM4P's LZFSE payload
    # itself: from the IMG4 the tree came from it must give the same bytes.
    img4 = args.device_tree.parent / "devicetree.img4"
    if args.device_tree.is_file() and img4.is_file():
        with tempfile.TemporaryDirectory(prefix="ipa-device-tree-") as directory:
            extracted = Path(directory) / "DeviceTree.d84ap"
            result = subprocess.run([sys.executable, "-I", str(ROOT / "scripts/extract_device_tree.py"), str(img4),
                                     "--output", str(extracted)], capture_output=True, text=True, timeout=120)
            same = extracted.is_file() and extracted.read_bytes() == args.device_tree.read_bytes()
        check("device-tree-extractor-decompresses-the-firmware-payload", result.returncode == 0 and same,
              result.stdout[-200:] + result.stderr[-600:])
    else:
        check.skip("device-tree-extractor-decompresses-the-firmware-payload", "no devicetree.img4 beside the device tree")
    stats_server = build_system_sample("NativeVMStatsServer", "vm_stats_pair.c")
    stats_client = build_system_sample("NativeVMStatsClient", "vm_stats_pair.c")
    with tempfile.TemporaryDirectory(prefix="ipa-vm-stats-") as directory:
        report = Path(directory) / "pair.json"
        stats_run = execute("vm-stats-pair", stats_server, "--client-app", stats_client,
                            "--dyld-cache", args.cache, "--dyld-start", "--device-state", directory,
                            "--exec-timeout-ms", "16000", "--report", report, "--", "serve")
        stats_pair = json.loads(report.read_bytes()) if report.exists() else {}
    check("vm-sampling-retires-peer-events-once-and-releases-wired-pages",
          stats_run.returncode == 0 and bool(stats_pair) and not stats_pair["server_stopped_by_host"]
          and all(stats_pair[role]["exit_code"] == 0 and not stats_pair[role]["fault"] for role in ("server", "client"))
          and "sampler exiting with 8192 resident pages, 8 wired" in stats_pair["server"]["stdout"]
          and "sampler retired once" in stats_pair["client"]["stdout"],
          stats_pair or stats_run.stderr[-1000:])
    memory_server =build_system_sample("NativeMemoryEntryServer", "memory_entry_pair.c")
    memory_client = build_system_sample("NativeMemoryEntryClient", "memory_entry_pair.c")
    report = REPORTS / "native-memory-entry-pair.json"
    with tempfile.TemporaryDirectory(prefix="ipa-memory-entry-pair-") as directory:
        result = execute("memory-entry-pair", memory_server, "--client-app", memory_client,
                         "--dyld-cache", args.cache, "--dyld-start", "--device-state", directory,
                         "--report", report, "--", "serve")
    memory_pair = json.loads(report.read_text(encoding="utf-8"))
    server_line = re.search(r"memory entry pair server: pid=(\d+) peer=(\d+) shared writes, purgeable state and source reuse verified\n\Z",
                               memory_pair["server"]["stdout"])
    client_line = re.fullmatch(r"memory entry pair client: pid=(\d+) peer=(\d+) cross-process backing lifetime verified\n",
                               memory_pair["client"]["stdout"])
    check("memory-entry-cross-task-transfer-sharing-purgeable-and-lifetime", result.returncode == 0 and
          not memory_pair["server_stopped_by_host"] and
          all(memory_pair[role]["exit_code"] == 0 and not memory_pair[role]["fault"] for role in ("server", "client")) and
          bool(server_line and client_line and server_line[1] == client_line[2] and
               server_line[2] == client_line[1] and server_line[1] != client_line[1]), memory_pair)
    owner_server = entitle(build_system_sample("NativeMemoryOwnershipServer", "memory_entry_ownership.c"),
                           "dev.ipaworkbench.ownership", {"com.apple.private.memory.ownership_transfer": True})
    owner_client = build_system_sample("NativeMemoryOwnershipClient", "memory_entry_ownership.c")
    report = REPORTS / "native-memory-entry-ownership.json"
    with tempfile.TemporaryDirectory(prefix="ipa-memory-entry-ownership-") as directory:
        result = execute("memory-entry-ownership", owner_server, "--client-app", owner_client,
                         "--dyld-cache", args.cache, "--dyld-start", "--device-state", directory,
                         "--report", report, "--", "serve")
    ownership = json.loads(report.read_text(encoding="utf-8"))
    check("memory-entry-ownership-moves-to-another-task-and-back", result.returncode == 0 and
          all(ownership[role]["exit_code"] == 0 and not ownership[role]["fault"] for role in ("server", "client")) and
          "moved to the client and back" in ownership["server"]["stdout"] and
          "charged for the server's memory until it was taken back" in ownership["client"]["stdout"], ownership)


def services(check, execute, args):
    foundation = build_system_sample("NativeFoundation", "foundation.m", "-framework", "Foundation")
    result = execute("service-instance-signal", foundation, "--dyld-cache", args.cache, "--dyld-start", "--", "process-service-signal")
    check("launchd-812-resolves-exact-instance-instead-of-absent-job", (result.returncode == 134 and
          "signal 9 to live service com.apple.WebKit.WebContent.01000000-0000-0000-0000-000000000000" in result.stderr) or
          (result.returncode == 0 and bool(re.search(r"known service instance signal returned [03]\n", result.stdout))),
          result.stdout + result.stderr[-1000:])
    result = subprocess.run([sys.executable, str(ROOT / "tests/verify_service_signal.py"),
                             "--runner", str(RUNNER), "--cache", str(args.cache)],
                            capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=90)
    check("launchd-sigkill-instance-port-death-and-sibling-survival", result.returncode == 0,
          result.stdout + result.stderr[-1000:])
    if (args.cache.parent / "rootfs.tar").exists():
        passive = build_system_sample("NativePassiveService", "passive_service.c")
        result = execute("passive-service", passive, "--dyld-cache", args.cache, "--dyld-start")
        check("non-launching-endpoint", result.returncode == 0 and "passive endpoint verified" in result.stdout and
              "/searchd mh=" not in result.stderr, result.stdout + result.stderr[-600:])
    bootstrap_sample = build_system_sample("NativeServiceBootstrap", "service_bootstrap.m", "-framework", "Foundation")
    result = execute("service-signal", bootstrap_sample, "--dyld-cache", args.cache, "--dyld-start", "--", "absent-service-signal")
    check("launchd-812-absent-job-and-invalid-signal-name", result.returncode == 0 and
          "service signal: absent job and invalid signal/name errors verified" in result.stdout,
          result.stdout + result.stderr[-650:])
    unbind_sample = build_system_sample("NativeUnbindEvents", "unbind_events.c")
    result = execute("unbind-events", unbind_sample, "--dyld-cache", args.cache, "--dyld-start")
    check("workqueue-event-unbind-and-redelivery", result.returncode == 0 and
          "ordinary=EINVAL duplicate=EALREADY events=2 errors=0" in result.stdout,
          result.stdout + result.stderr[-650:])
    result = execute("service-bootstrap", bootstrap_sample, "--dyld-cache", args.cache, "--dyld-start")
    check("launchd-710-absent-service-and-ordinary-job", result.returncode == 0 and
          "absent service error=113" in result.stdout and "ordinary job error=125" in result.stdout and
          "bootstrap template set, replaced and cleared" in result.stdout,
          result.stdout + result.stderr[-650:])
    result = execute("system-service", foundation, "--dyld-cache", args.cache, "--dyld-start", "--", "system-service")
    check("launchd-system-service-reuses-one-port-across-domains", result.returncode == 0 and
          "process and default domain lookups returned the same live port" in result.stdout and
          result.stderr.count("[exec] /System/Library/Frameworks/MediaAccessibility.framework/XPCServices/") == 1,
          result.stdout + result.stderr[-650:])
    # 21D61 XPCService EnvironmentVariables: {} and one string pair.
    # A returned port alone does not establish that libxpc checked in.
    for mode, label, framework in (
        ("system-context", "com.apple.siri.context.service", "ContextKit"),
        ("service-env", "com.apple.HealthAlgorithms.HistoricalAnalyzerService", "HealthAlgorithms"),
    ):
        result = execute(mode, foundation, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel", "--", mode)
        check("launchd-718-" + mode, result.returncode == 0 and
              "process and default domain lookups returned the same live port" in result.stdout and
              result.stderr.count(f"[exec] /System/Library/PrivateFrameworks/{framework}.framework/XPCServices/") == 1 and
              "msgh_id=1073742542 -> x0=0 " in result.stderr and
              f"[bootstrap] check-in {label} flags=0 error=0 receive=1" in result.stderr,
              result.stdout + result.stderr[-750:])
    for mode, reason in (("service-policy", "activation of bundled service com.apple.MTLCompilerService at "),
                         ("manager-name", "vproc swap outgsk 6 ingsk 0 outside the system domain")):
        result = execute(mode, foundation, "--dyld-cache", args.cache, "--dyld-start", "--", mode)
        check("launchd-reject-" + mode, result.returncode == 134 and
              "bootstrap service " + reason in result.stderr, result.stdout + result.stderr[-750:])
    report = REPORTS / "native-dyld-foundation.json"
    result = execute("foundation", foundation, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel", "--report", report)
    data = json.loads(report.read_text(encoding="utf-8"))
    expected = "Foundation east/west 2\nbootstrap lookup=1102 port=0\nbootstrap message=91 payload=12345\n"
    check("real-foundation-and-bootstrap-lookup", result.returncode == 0 and data["result"]["exit_code"] == 0
          and result.stdout == expected and data["result"]["stdout"] == expected and data["result"]["fault"] is None
          and "[bootstrap] lookup dev.ipaworkbench.absent -> unknown service" in result.stderr, data)
    check("bootstrap-register-lookup-ipc-and-port-death", result.returncode == 0 and all(line in result.stderr for line in (
        "[bootstrap] register dev.ipaworkbench.foundation -> ok", "[bootstrap] register dev.ipaworkbench.foundation -> active service",
        "[bootstrap] lookup dev.ipaworkbench.foundation -> ok", "msgh_id=91 -> x0=0",
        "[bootstrap] lookup dev.ipaworkbench.foundation -> unknown service")), data)
    result = execute("user-bootstrap-lookup", foundation, "--dyld-cache", args.cache, "--dyld-start",
                     "--", "user-bootstrap-lookup")
    check("launchd-207-absent-in-user-domain", result.returncode == 0 and
          "user bootstrap lookup error=1102 no-port=1" in result.stdout, result.stdout + result.stderr[-600:])
    result = execute("process-domain", foundation, "--dyld-cache", args.cache, "--dyld-start",
                     "--trace-kernel", "--", "process-domain")
    check("launchd-802-initialize-process-domain-and-reject-duplicate", result.returncode == 0 and
          "process domain first=0 duplicate=37" in result.stdout and "paths=1 environment=1 error=0" in result.stderr,
          result.stdout + result.stderr[-500:])
    result = execute("large-process-domain", foundation, "--dyld-cache", args.cache, "--dyld-start",
                     "--trace-kernel", "--", "large-process-domain")
    check("launchd-out-of-line-process-domain", result.returncode == 0 and
          "process domain first=0 duplicate=37" in result.stdout and "paths=901 environment=1 error=0" in result.stderr,
          result.stdout + result.stderr[-500:])
    result = execute("library-search", foundation, "--dyld-cache", args.cache, "--dyld-start",
                     "--trace-kernel", "--", "library-search")
    check("launchd-800-search-real-library-tree", result.returncode == 0 and
          "bundle discovery completed twice" in result.stdout and
          "discovered 1 services in 2 paths" in result.stderr, result.stdout + result.stderr[-500:])
    result = execute("bootstrap-info", foundation, "--dyld-cache", args.cache, "--dyld-start", "--", "bootstrap-info")
    check("launchd-711-bootstrap-info-of-ordinary-job", result.returncode == 0 and
          "ordinary job bootstrap info absent=1 error=125" in result.stdout, result.stdout + result.stderr[-500:])
    result = execute("process-service-absent", foundation, "--dyld-cache", args.cache, "--dyld-start",
                     "--", "process-service-absent")
    check("launchd-803-repeat-and-804-absent-in-own-domain", result.returncode == 0 and
          "process service error=3 port=0" in result.stdout and
          "missing UUID=EINVAL absent service=ESRCH" in result.stdout, result.stdout + result.stderr[-500:])
    result = execute("process-service-bundled", foundation, "--dyld-cache", args.cache, "--dyld-start",
                     "--", "process-service-bundled")
    check("launchd-804-starts-one-sealed-application-service", result.returncode == 0 and
          "repeated lookups returned the same service port" in result.stdout and
          result.stderr.count("[exec] /System/Library/Frameworks/AVKit.framework/") == 1,
          result.stdout + result.stderr[-500:])
    result = execute("process-service-intents", foundation, "--dyld-cache", args.cache, "--dyld-start",
                     "--", "process-service-intents")
    check("launchd-unmanaged-unreported-service-discovery-and-reuse", result.returncode == 0 and
          "repeated lookups returned the same service port" in result.stdout and
          result.stderr.count("[exec] /System/Library/Frameworks/Intents.framework/") == 1,
          result.stdout + result.stderr[-500:])
    if (args.cache.parent / "cryptex-modes.tsv").is_file():
        result = execute("web-service-instances", foundation, "--dyld-cache", args.cache, "--dyld-start",
                         "--", "process-service-instances")
        check("launchd-reuses-uuid-and-starts-distinct-cryptex-service-instances",
              result.returncode == 0 and "repeated UUID reused its port" in result.stdout and
              result.stderr.count("[exec] /System/Library/Frameworks/WebKit.framework/XPCServices/") == 2,
              result.stdout + result.stderr[-500:])
        demand = build_system_sample("NativeServiceDemand", "service_demand.m", "-framework", "Foundation")
        for mode in ("idle", "send"):
            result = execute("web-service-" + mode, demand, "--dyld-cache", args.cache, "--dyld-start",
                             "--exec-timeout-ms", "15000", "--", mode,
                             env=dict(os.environ, IPA_TRACE_LAUNCH_BOOTSTRAP="1"))
            events = [dict(re.findall(r"(\w+)=(\S+)", line)) for line in result.stderr.splitlines()
                      if "[launch-bootstrap]" in line and "service=com.apple.WebKit.Networking " in line]
            steps = [event.get("op") for event in events]
            starts = re.findall(r"\[exec\] \S+/com\.apple\.WebKit\.Networking .*?pid=(\d+)", result.stderr)
            passed = (result.returncode == 0 and steps[:2] == ["lookup", "710"] and
                      events[0].get("bytes") == "0" and int(events[1].get("bytes", "0")) > 0 and
                      all(event.get("bytes") == events[1]["bytes"] and event.get("type") == "f000" and
                          event.get("environment") == "f000" and event.get("valid") == "1" and
                          event.get("error") == "0" and event.get("creator") == events[0].get("pid")
                          for event in events[1:]))
            if mode == "idle":
                passed = passed and len(steps) == 2 and not starts and "idle listener left" in result.stdout
            else:
                passed = (passed and len(starts) == 1 and steps[2:4] == ["demand", "711"] and
                          all(e["op"] == "711" and e.get("pid") == starts[0] for e in events[3:]) and
                          "demand submitted after delayed bootstrap" in result.stdout)
            check("launchd-instance-demand-" + mode, passed, [steps, starts, result.stdout, result.stderr[-600:]])
    result = execute("user-domain-lookup", foundation, "--dyld-cache", args.cache, "--dyld-start",
                     "--", "user-domain-lookup")
    check("launchd-804-absent-in-current-user-domain", result.returncode == 0 and
          "user-domain uid=501 lookup=3 port=0" in result.stdout, result.stdout + result.stderr[-400:])
    result = execute("privileged-missing", foundation, "--dyld-cache", args.cache, "--dyld-start",
                     "--", "privileged-missing")
    check("launchd-804-privileged-missing-service", result.returncode == 0 and
          "privileged lookup flags=8 error=3 port=0" in result.stdout, result.stdout + result.stderr[-400:])
    for mode, flags in (("connection-lookup", 0), ("connection-lookup-any", 0x200)):
        result = execute(mode, foundation, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel", "--", mode)
        check(f"launchd-804-service-right-and-port-death-flags-{flags:#x}", result.returncode == 0 and
              result.stdout == "Foundation east/west 2\nbootstrap lookup=3 port=0\nbootstrap message=91 payload=12345\n"
              and "[bootstrap] connection lookup dev.ipaworkbench.foundation -> ok" in result.stderr
              and "[bootstrap] connection lookup dev.ipaworkbench.foundation -> unknown service" in result.stderr,
              result.stdout + result.stderr[-500:])
    result = execute("service-checkin", foundation, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel",
                     "--launchd-service", "dev.ipaworkbench.listener", "--", "check-in")
    check("launchd-805-queued-message-and-receive-right", result.returncode == 0 and
          result.stdout == "check-in denied=1 duplicate=37 queued=105 returned=106\n" and
          "[bootstrap] check-in dev.ipaworkbench.listener flags=0 error=0 receive=1" in result.stderr,
          result.stdout + result.stderr[-650:])
    result = execute("job-endpoint", foundation, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel",
                     "--", "job-endpoint")
    check("launchd-805-app-job-endpoint-flag-0x10", result.returncode == 0 and
          result.stdout == "job endpoint check-in receive=1 duplicate=37\n" and
          "[bootstrap] check-in dev.ipaworkbench.job-endpoint flags=0x10 error=0 receive=1" in result.stderr,
          result.stdout + result.stderr[-650:])
    result = execute("connection-port", foundation, "--dyld-cache", args.cache, "--dyld-start",
                     "--launchd-service", "dev.ipaworkbench.listener", "--", "connection-port")
    check("mach-service-connection-port-rights-and-queue", result.returncode == 0 and
          "connection port errors=4,15,17,20 limit=3 message=42 policy=0" in result.stdout,
          result.stdout + result.stderr[-500:])
    voucher_copy = build_system_sample("NativeVoucherCopy", "voucher_copy.c")
    result = execute("voucher-copy", voucher_copy, "--dyld-cache", args.cache, "--dyld-start")
    check("voucher-copy-bank-empty-wildcard-reference-and-errors", result.returncode == 0 and
          result.stdout == "voucher COPY: bank, empty, all, sequence, references, errors and message delivery verified\n",
          result.stdout + result.stderr[-950:])
    cpu_load = build_system_sample("NativeHostCpuLoad", "host_cpu_load.c")
    result = execute("host-cpu-load", cpu_load, "--dyld-cache", args.cache, "--dyld-start")
    check("host-cpu-load-real-sums-capacity-shared-cache-and-refresh", result.returncode == 0 and
          result.stdout == "host CPU load: per-CPU sums, counts, 32/64-bit calls, cache and refresh verified\n",
          result.stdout + result.stderr[-950:])
    limits = build_system_sample("NativeMemoryLimits", "memorystatus_limits.c")
    result = execute("memory-excess-denied", limits, "--dyld-cache", args.cache, "--dyld-start", "--", "excess-denied")
    check("memorystatus-excess-authorization-precedes-validation", result.returncode == 0 and
          result.stdout == "excess: EPERM before validation\n", result.stdout + result.stderr[-500:])
    result = execute("memory-limits-denied", limits, "--dyld-cache", args.cache, "--dyld-start")
    check("memory-limits-denied-before-invalid-arguments", result.returncode == 0 and
          result.stdout == "memorystatus denied: EPERM before argument validation\n",
          result.stdout + result.stderr[-650:])
    with tempfile.TemporaryDirectory(prefix="ipa-memlimits-") as directory:
        signed_limits = Path(directory) / limits.name
        shutil.copytree(limits, signed_limits)
        entitlement = Path(directory) / "limits.plist"
        entitlement.write_bytes(plistlib.dumps({"com.apple.private.memorystatus": True}))
        # Development fixture for this kernel's signed-entitlement check;
        # this grants no platform trust and never changes an original app.
        compile_command([str(THEOS / "bin/ldid.exe"), "-Cadhoc", "-S" + str(entitlement),
                         str(signed_limits / "NativeMemoryLimits")])
        result = execute("memory-limits-authorized", signed_limits, "--dyld-cache", args.cache,
                         "--dyld-start", "--", "authorized")
        check("memory-limits-current-unlimited-state-layout-and-errors", result.returncode == 0 and
              result.stdout == "memorystatus authorized: unlimited 16/24 bytes, flags, errors and copyout verified\n",
              result.stdout + result.stderr[-950:])
        result = execute("memory-excess-authorized", signed_limits, "--dyld-cache", args.cache,
                         "--dyld-start", "--", "excess")
        check("memorystatus-excess-input-order-and-eight-byte-copyout", result.returncode == 0 and
              result.stdout == "excess: zero unlimited, eight-byte copyout, validation and ESRCH\n",
              result.stdout + result.stderr[-650:])
    dead_name = build_system_sample("NativeDeadName", "dead_name.c")
    result = execute("dead-name", dead_name, "--dyld-cache", args.cache, "--dyld-start")
    check("dead-name-cancel-rearm-and-urefs", result.returncode == 0 and
          result.stdout == "dead name: cancel, rearm, one notification, two refs\n", result.stdout + result.stderr[-650:])
    targeted = build_system_sample("NativeExtensionTarget", "extension_target.c")
    result = execute("extension-target", targeted, "--dyld-cache", args.cache, "--dyld-start")
    check("sandbox-extension-target-pid-and-version", result.returncode == 0 and
          result.stdout == "targeted extension: PID, version, ESRCH and orphan flag EINVAL\n", result.stdout + result.stderr[-650:])
    user_state = build_system_sample("NativeSandboxUser", "sandbox_user.c")
    result = execute("sandbox-user-denied", user_state, "--dyld-cache", args.cache, "--dyld-start")
    check("sandbox-user-update-denied", result.returncode == 0 and
          result.stdout == "user state: update denied\n", result.stdout + result.stderr[-650:])
    with tempfile.TemporaryDirectory(prefix="ipa-user-state-") as directory:
        signed_user = Path(directory) / user_state.name
        shutil.copytree(user_state, signed_user)
        entitlement = Path(directory) / "user.plist"
        entitlement.write_bytes(plistlib.dumps({"com.apple.private.security.container-manager": True}))
        compile_command([str(THEOS / "bin/ldid.exe"), "-Cadhoc", "-S" + str(entitlement), str(signed_user / "NativeSandboxUser")])
        result = execute("sandbox-user", signed_user, "--dyld-cache", args.cache, "--dyld-start", "--", "authorized")
        check("sandbox-user-update-and-inspect", result.returncode == 0 and
              result.stdout == "user state: create, short copyout, readback, invalidate, root\n", result.stdout + result.stderr[-650:])
    cdhash_app = build_system_sample("NativeCDHash", "csops_cdhash.c")
    code = (cdhash_app / "NativeCDHash").read_bytes()
    command = 32
    for _ in range(struct.unpack_from("<I", code, 16)[0]):
        kind, size = struct.unpack_from("<II", code, command)
        if kind == 0x1d:  # LC_CODE_SIGNATURE, single SHA-256 CodeDirectory in this fixture
            blob = struct.unpack_from("<I", code, command + 8)[0]
            cd = blob + struct.unpack_from(">I", code, blob + 16)[0]
            magic, length = struct.unpack_from(">II", code, cd)
            assert magic == 0xfade0c02 and code[cd + 37] == 2
            expected_hash = hashlib.sha256(code[cd:cd + length]).hexdigest()[:40]
            break
        command += size
    else:
        raise ValueError("missing sample CodeDirectory")
    result = execute("csops-cdhash", cdhash_app, "--dyld-cache", args.cache, "--dyld-start")
    check("csops-cdhash-selected-directory-and-audit-token", result.returncode == 0 and
          result.stdout == expected_hash + "\n", result.stdout + result.stderr[-650:])
    storage = build_system_sample("NativeStorageClass", "storage_class.c")
    entitle(storage, "dev.ipaworkbench.native.nativestorageclass", {"com.apple.rootless.storage.TestStorage": True})
    result = execute("storage-class", storage, "--dyld-cache", args.cache, "--dyld-start")
    check("storage-class-denied", result.returncode == 0 and "storage class denied" in result.stdout,
          result.stdout + result.stderr[-600:])
    bootarg = build_system_sample("NativeAMFIBootarg", "amfi_bootarg.c")
    result = execute("amfi-bootarg", bootarg, "--dyld-cache", args.cache, "--dyld-start")
    check("amfi-bootarg-query-release-kernel", result.returncode == 0 and
          result.stdout == "AMFI bootarg query: ENOSYS without touching payload\n", result.stdout + result.stderr[-650:])
    root_parent = build_system_sample("NativeRootParent", "root_parent.c")
    result = execute("root-parent", root_parent, "--dyld-cache", args.cache, "--dyld-start")
    check("getattrlist-root-without-parent-vnode", result.returncode == 0 and
          result.stdout == "root: no parent, link ID compact and padded\n", result.stdout + result.stderr[-650:])
    if (args.cache.parent / "rootfs.tar").is_file():
        acl = build_system_sample("NativeChmodAcl", "chmod_acl.c")
        with tempfile.TemporaryDirectory() as directory:
            result = execute("chmod-acl", acl, "--dyld-cache", args.cache, "--dyld-start", "--device-state", directory)
            check("chmod-acl-without-extended-security", result.returncode == 0 and
                  result.stdout == "ACL: copyin, lookup, ENOTSUP and unchanged mode\n", result.stdout + result.stderr[-650:])
        mount = build_system_sample("NativeContainerMount", "container_mount.c")
        result = execute("container-mount", mount, "--dyld-cache", args.cache, "--dyld-start")
        check("container-parent-data-and-readonly-bundle", result.returncode == 0 and
              result.stdout == "containers: root on data, bundle read-only\n", result.stdout + result.stderr[-650:])
        children = build_system_sample("NativeDirCount", "dir_entrycount.c")
        result = execute("dir-entrycount", children, "--dyld-cache", args.cache, "--dyld-start")
        check("bulk-directory-immediate-child-count", result.returncode == 0 and
              result.stdout == "bulk directory children: two then zero\n", result.stdout + result.stderr[-650:])
    sandbox_state = build_system_sample("NativeSandboxState", "sandbox_state.c")
    result = execute("sandbox-state", sandbox_state, "--dyld-cache", args.cache, "--dyld-start")
    check("sandbox-state-no-label-errors-copyin-and-wrapper", result.returncode == 0 and
          result.stdout == "sandbox state flags: no-label EINVAL, PID/version, string bounds, copyin and original wrapper verified\n"
          "sandbox user-state inspection: ENOTSUP, EINVAL, EPERM and EFAULT verified\n",
          result.stdout + result.stderr[-950:])
    freezing = build_system_sample("NativeFreezePreferences", "freeze_preferences.c")
    result = execute("freeze-preferences-ordinary", freezing, "--dyld-cache", args.cache, "--dyld-start")
    check("freeze-self-opt-out-authorization-and-query-errors", result.returncode == 0 and
          result.stdout == "freeze preference ordinary: default disabled, self opt-out, enable denied, buffers and errors verified\n",
          result.stdout + result.stderr[-950:])
    with tempfile.TemporaryDirectory(prefix="ipa-freeze-preferences-") as directory:
        signed_freezing = Path(directory) / freezing.name
        shutil.copytree(freezing, signed_freezing)
        entitlement = Path(directory) / "freeze.plist"
        entitlement.write_bytes(plistlib.dumps({"com.apple.private.memorystatus": True}))
        compile_command([str(THEOS / "bin/ldid.exe"), "-Cadhoc", "-S" + str(entitlement),
                         str(signed_freezing / "NativeFreezePreferences")])
        result = execute("freeze-preferences-authorized", signed_freezing, "--dyld-cache", args.cache,
                         "--dyld-start", "--", "authorized")
        check("freeze-authorized-preference-is-distinct-from-frozen-state", result.returncode == 0 and
              result.stdout == "freeze preference authorized: enable/disable, return values, buffers and errors verified; never frozen\n",
              result.stdout + result.stderr[-950:])
    thread_exceptions = build_system_sample("NativeThreadExceptions", "thread_exceptions.c")
    result = execute("thread-exceptions", thread_exceptions, "--dyld-cache", args.cache, "--dyld-start")
    check("thread-exceptions-registration-swap-isolation-rights-and-cleanup", result.returncode == 0 and
          result.stdout == "thread exceptions: registration, get/swap, references, isolation, errors and exit cleanup verified\n",
          result.stdout + result.stderr[-950:])
    result = execute("thread-mach-exception-fault", thread_exceptions, "--dyld-cache", args.cache,
                     "--dyld-start", "--", "fault")
    check("thread-mach-exception-does-not-fall-through-to-bsd-signal", result.returncode == 134 and
          "EXC_BAD_ACCESS delivery to a Mach exception port is not implemented (thread)" in result.stderr,
          result.stdout + result.stderr[-950:])
    thread_voucher = build_system_sample("NativeThreadVoucher", "thread_voucher.c")
    result = execute("thread-voucher", thread_voucher, "--dyld-cache", args.cache, "--dyld-start")
    check("thread-voucher-retention-isolation-and-combined-errors", result.returncode == 0 and
          result.stdout == "voucher retained after deallocation, peer isolated, cleared; errno=2,94,22\n",
          result.stdout + result.stderr[-650:])
    result = execute("user-sessions", foundation, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel",
                     "--", "sessions")
    check("launchd-foreground-user-domain-and-job-session", result.returncode == 0 and
          result.stdout == "sessions foreground=501 error=0 session=501\n" and
          result.stderr.count("[bootstrap] user sessions: foreground=501 session=501") == 3,
          result.stdout + result.stderr[-500:])
    result = execute("prelogin-sessions", foundation, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel",
                     "--no-user-session", "--", "prelogin")
    check("launchd-user-sessions-without-login-domains", result.returncode == 0 and
          result.stdout == "sessions foreground=4294967195 error=112 session=0\n" and
          result.stderr.count("[bootstrap] user sessions:") == 3, result.stdout + result.stderr[-500:])


def validation(check, execute, args, dyld_app, sample, vm_probe):
    available = build_system_sample("NativeAvailableFootprint", "available_footprint.c",
                                    "-framework", "IOSurface", "-framework", "CoreFoundation")
    for mode, expected in (("track", "unmanaged tracked task remaining=0 clean dirty clean"),
                           ("surface", "IOSurface footprint remaining +1048576 then restored")):
        result = execute(f"available-{mode}", available, "--dyld-cache", args.cache, "--dyld-start", "--", mode)
        check(f"memorystatus-and-task-vm-remaining-{mode}", result.returncode == 0 and
              result.stdout == expected + "\n", result.stdout + result.stderr[-500:])
    empty = build_system_sample("NativeNoEntitlements", "entitlements.c")
    jumbo = build_system_sample("NativeJumbo", "jumbo.c")
    cache_probe = vm_probe("cache-cow-probe")
    if cache_probe.is_file():
        cache_result = subprocess.run([str(cache_probe), str(args.cache.resolve())], capture_output=True,
                                      text=True, encoding="utf-8", errors="replace", timeout=75, cwd=ROOT)
        check("shared-region-rebase-identity-cow-isolation-and-accounting",
              cache_result.returncode == 0 and "private tail, remap and fixed overwrite verified" in cache_result.stdout
              and "commpage: two tasks, late join, boot isolation and read-only maximum verified" in cache_result.stdout
              and "rebased bytes, concurrent reuse, private writes, protections, replacement and detach" in cache_result.stdout,
              cache_result.stdout + cache_result.stderr[-800:])
    elif args.vm_stage:
        check("shared-region-rebase-identity-cow-isolation-and-accounting", False, f"missing {cache_probe}")
    else:
        check.skip("shared-region-rebase-identity-cow-isolation-and-accounting", "no cache-cow-probe")
    burst = subprocess.run([str(vm_probe("audio-burst-probe"))], capture_output=True, text=True,
                           encoding="utf8", errors="replace", timeout=15, cwd=ROOT)
    check("muted-output-two-4096-frame-cycles-without-drops", burst.returncode == 0 and
          "prime_ms=80 first=4096 second=4096 submitted=8192" in burst.stdout and "dropped=0" in burst.stdout,
          burst.stdout + burst.stderr[-400:])
    sparse = subprocess.run([str(vm_probe("sparse-vm-probe"))], capture_output=True, text=True,
                            encoding="utf-8", errors="replace", timeout=45, cwd=ROOT)
    checked = subprocess.run([str(vm_probe("sparse-vm-probe")), "--verify-checked"], capture_output=True,
                             text=True, encoding="utf-8", errors="replace", timeout=45, cwd=ROOT)
    check("checked-access-maps-remote-protection-and-replacement", checked.returncode == 0 and
          "two maps, cross-page, fetch, replacement and remote protection verified" in checked.stdout,
          checked.stdout + checked.stderr[-650:])
    check("sparse-anonymous-commit-protection-and-replacement", sparse.returncode == 0 and
          "36 GiB virtual, initial commit 0, three touched pages 49152 bytes, final commit 0" in sparse.stdout,
          sparse.stdout + sparse.stderr[-650:])
    check("jit-map-only-once-including-after-deallocation", sparse.returncode == 0 and
          "JIT map succeeded once, second request rejected before and after unmap" in sparse.stdout,
          sparse.stdout + sparse.stderr[-650:])
    placement = subprocess.run([str(vm_probe("jit-placement-probe"))], capture_output=True, text=True,
                               encoding="utf-8", errors="replace", timeout=45, cwd=ROOT)
    check("jit-random-placement-excludes-complete-shared-region", placement.returncode == 0 and
          "JIT placement excludes the complete shared region; valid windows and failures preserve state"
          in placement.stdout, placement.stdout + placement.stderr[-650:])
    memory_entry_host = subprocess.run([str(vm_probe("memory-entry-probe"))], capture_output=True, text=True,
                                       encoding="utf-8", errors="replace", timeout=45, cwd=ROOT)
    check("memory-entry-host-backing-cross-map-purgeable-and-accounting", memory_entry_host.returncode == 0 and
          "memory entry backing: lifetime, cross-map sharing, purgeable state and accounting verified"
          in memory_entry_host.stdout, memory_entry_host.stdout + memory_entry_host.stderr[-800:])
    surface_cache_host = subprocess.run([str(vm_probe("surface-cache-probe"))], capture_output=True,
                                       text=True, encoding="utf-8", errors="replace", timeout=45, cwd=ROOT)
    check("iosurface-host-pixels-and-status-cached", surface_cache_host.returncode == 0 and
          "surface cache: invalid sizes leave output and guest mappings unchanged" in surface_cache_host.stdout,
          surface_cache_host.stdout + surface_cache_host.stderr[-800:])
    result = execute("ordinary-jumbo-vm", jumbo, "--dyld-cache", args.cache, "--dyld-start")
    check("ordinary-map-limit-and-sparse-anonymous-protection", result.returncode == 0 and
          "36 GiB mmap errno=12" in result.stdout and "36 GiB mach_vm_map kr=3" in result.stdout and
          "sparse anonymous VM OK" in result.stdout, result.stdout + result.stderr[-650:])
    jit = build_system_sample("NativeJitMemory", "jit_memory.c")
    result = execute("ordinary-jit-vm", jit, "--dyld-cache", args.cache, "--dyld-start")
    check("ordinary-jit-denied-and-six-conflicting-flags", result.returncode == 0 and
          "ordinary MAP_JIT errno=22" in result.stdout and
          "six MAP_JIT flag conflicts rejected" in result.stdout, result.stdout + result.stderr[-650:])
    shared_sparse = build_system_sample("NativeSharedSparse", "shared_sparse.c")
    result = execute("sparse-shared-alias", shared_sparse, "--dyld-cache", args.cache, "--dyld-start")
    check("random-sparse-shared-alias-and-independent-lifetime", result.returncode == 0 and
          "shared random remap kr=0 prot=3/7" in result.stdout and
          "sparse shared alias preserves bytes, protections and object lifetime" in result.stdout,
          result.stdout + result.stderr[-650:])
    check("jit-sparse-shared-alias-first-touch-and-realias", sparse.returncode == 0 and
          "sparse JIT alias and re-alias share first-touch pages and survive source removal" in sparse.stdout,
          sparse.stdout + sparse.stderr[-650:])
    check("private-copy-over-shared-pages-keeps-other-mappings", result.returncode == 0 and sparse.returncode == 0 and
          "private overwrite kr=0 destination=91 old alias=17 donor=91" in result.stdout and
          "private copies replace shared pages without changing their other mappings" in sparse.stdout,
          result.stdout + sparse.stdout + sparse.stderr[-650:])
    fault_signal = build_system_sample("NativeFaultSignal", "fault_signal.c")
    result = execute("synchronous-fault-signals", fault_signal, "--dyld-cache", args.cache, "--dyld-start")
    check("synchronous-fault-signals-retry-address-pc-and-discarded-load", result.returncode == 0 and
          "fault signals: SIGBUS retry, SIGSEGV recovery, FAR and saved PC verified" in result.stdout,
          result.stdout + result.stderr[-650:])
    cryptex = ROOT / ".build/compatibility/restore-21D61/087-41301-059.dmg.trustcache"
    static = ROOT / ".build/references/kernel-21D61/StaticTrustCache.img4"
    if cryptex.is_file() and static.is_file():
        with tempfile.TemporaryDirectory(prefix="ipa-trust-") as directory:
            bad_cache = Path(directory) / "modified.trustcache"
            tampered = bytearray(cryptex.read_bytes())
            tampered[-1] ^= 1
            bad_cache.write_bytes(tampered)
            probe = RUNNER.parent / "trust-cache-probe.exe"
            webcontent = args.cache.parent / "root/private/preboot/Cryptexes/OS/System/Library/Frameworks/WebKit.framework/XPCServices/com.apple.WebKit.WebContent.xpc/com.apple.WebKit.WebContent"
            result = subprocess.run([str(probe), str(webcontent), str(cryptex),
                                     str(static), str(bad_cache)], capture_output=True, text=True,
                                    encoding="utf-8", errors="replace", timeout=45, cwd=ROOT)
            check("cryptex-signed-membership-and-trust-domain-isolation", result.returncode == 0 and
                  "original signature listed; static domain, hash type, changed hash and tampering isolated" in result.stdout,
                  result.stdout + result.stderr[-650:])
        with tempfile.TemporaryDirectory(prefix="ipa-jit-entitlements-") as directory:
            entitlement = Path(directory) / "jit.plist"
            entitlement.write_bytes(plistlib.dumps({"com.apple.private.verified-jit": True}))
            compile_command([str(THEOS / "bin/ldid.exe"), "-Cadhoc", "-S" + str(entitlement), str(jumbo / "NativeJumbo")])
            result = execute("untrusted-private-jit", jumbo, "--dyld-cache", args.cache, "--dyld-start",
                             "--cryptex-trust-cache", cryptex)
            check("adhoc-private-jit-entitlement-cannot-expand-map", result.returncode == 0 and
                  "36 GiB mmap errno=12" in result.stdout and "36 GiB mach_vm_map kr=3" in result.stdout and
                  "sparse anonymous VM OK" in result.stdout, result.stdout + result.stderr[-650:])
            # kern_exec.c proc_apply_jit_and_vm_policies: any developer can have these two.
            for name in ("extended-virtual-addressing", "increased-memory-limit"):
                entitlement.write_bytes(plistlib.dumps({"com.apple.developer.kernel." + name: True}))
                compile_command([str(THEOS / "bin/ldid.exe"), "-Cadhoc", "-S" + str(entitlement), str(jumbo / "NativeJumbo")])
                result = execute(name, jumbo, "--dyld-cache", args.cache, "--dyld-start",
                                 "--cryptex-trust-cache", cryptex, "--", "jumbo")
                check("developer-" + name + "-expands-map", result.returncode == 0 and
                      "36 GiB mmap errno=0" in result.stdout and "36 GiB mach_vm_map kr=0" in result.stdout and
                      "sparse anonymous VM OK" in result.stdout, result.stdout + result.stderr[-650:])
            # Still signed with increased-memory-limit: kern.entitled_max_task_pmem.
            compile_command([str(THEOS / "bin/ldid.exe"), "-Cadhoc", "-S" + str(entitlement), str(available / "NativeAvailableFootprint")])
            result = execute("increased-footprint", available, "--dyld-cache", args.cache, "--dyld-start", "--", "surface", "6144")
            check("developer-increased-memory-limit-raises-footprint-limit", result.returncode == 0 and
                  result.stdout == "IOSurface footprint remaining +1048576 then restored\n", result.stdout + result.stderr[-650:])
            entitlement.write_bytes(plistlib.dumps({"dynamic-codesigning": True}))
            compile_command([str(THEOS / "bin/ldid.exe"), "-Cadhoc", "-S" + str(entitlement), str(jit / "NativeJitMemory")])
            result = execute("untrusted-dynamic-codesigning", jit, "--dyld-cache", args.cache, "--dyld-start",
                             "--cryptex-trust-cache", cryptex)
            check("adhoc-dynamic-codesigning-cannot-authorize-jit", result.returncode == 0 and
                  "ordinary MAP_JIT errno=22" in result.stdout and
                  "six MAP_JIT flag conflicts rejected" in result.stdout, result.stdout + result.stderr[-650:])
            result = execute("wrong-cryptex-cache", jumbo, "--dyld-cache", args.cache, "--dyld-start",
                             "--cryptex-trust-cache", static)
            check("wrong-cryptex-trust-payload-rejected-before-entry", result.returncode == 3 and
                  "verified 21D61 trcs payload" in result.stderr, result.stderr[-650:])
        # The copied runner can stay locked briefly after it exits on Windows.
        with tempfile.TemporaryDirectory(prefix="ipa-trust-install-", ignore_cleanup_errors=True) as directory:
            isolated = Path(directory) / RUNNER.name
            shutil.copy2(RUNNER, isolated)
            shutil.copy2(RUNNER.parent / "sysctl-21D61.tsv", isolated.parent)
            sidecar = isolated.parent / "cryptex.trustcache"
            shutil.copy2(cryptex, sidecar)
            def installed_trust(*extra):
                return subprocess.run([str(isolated), str(dyld_app), "--dyld-cache", str(args.cache),
                                       "--dyld-start", "--device-state", str(Path(directory) / "device"),
                                       *map(str, extra)], capture_output=True, text=True,
                                      encoding="utf-8", errors="replace", timeout=120, cwd=ROOT)
            result = installed_trust()
            check("runner-adjacent-cryptex-trust-discovery", result.returncode == 7 and
                  result.stdout == EXPECTED_OUTPUT, result.stdout + result.stderr[-650:])
            sidecar.write_bytes(tampered)
            result = installed_trust()
            check("corrupt-default-cryptex-trust-stops-before-entry", result.returncode == 3 and
                  "verified 21D61 trcs payload" in result.stderr, result.stderr[-650:])
            result = installed_trust("--cryptex-trust-cache", cryptex)
            check("explicit-cryptex-trust-overrides-invalid-default", result.returncode == 7 and
                  result.stdout == EXPECTED_OUTPUT, result.stdout + result.stderr[-650:])
    result = execute("entitlements-empty", empty, "--dyld-cache", args.cache, "--dyld-start")
    check("csops-absent-der-preserves-buffer", result.returncode == 0 and
          result.stdout == "entitlements absent\n", result.stdout + result.stderr[-450:])
    app = build_system_sample("NativeEntitlements", "entitlements.c")
    with tempfile.TemporaryDirectory() as tmp:
        plist = Path(tmp) / "fixture.plist"
        plist.write_bytes(plistlib.dumps({"dev.ipaworkbench.sample": True, "com.apple.private.vfs.allow-low-space-writes": True}))
        binary = app / "NativeEntitlements"
        compile_command([str(THEOS / "bin/ldid.exe"), "-Cadhoc", "-S" + str(plist), str(binary)])
        # Reference bytes from the signed test build, including the blob header.
        code = binary.read_bytes()
        offset = 32
        for _ in range(struct.unpack_from("<I", code, 16)[0]):
            command, length = struct.unpack_from("<II", code, offset)
            if command == 0x1d:
                sig = struct.unpack_from("<I", code, offset + 8)[0]
                break
            offset += length
        else:
            raise ValueError("missing sample signature")
        index = struct.iter_unpack(">II", code[sig+12:sig+12+8*struct.unpack_from(">I", code, sig+8)[0]])
        der_at = sig + dict(index)[7]
        size = struct.unpack_from(">I", code, der_at + 4)[0]
        expected = code[der_at:der_at+size].hex() + "\n"
        result = execute("entitlements-present", app, "--dyld-cache", args.cache, "--dyld-start", "--", "der")
        check("csops-der-length-and-exact-bytes", result.returncode == 0 and result.stdout == expected,
              result.stdout + result.stderr[-450:])
        sectask = build_system_sample("NativeSecTaskEntitlement", "sectask_entitlement.c", "-framework", "Security",
                                      "-framework", "CoreFoundation")
        compile_command([str(THEOS / "bin/ldid.exe"), "-Cadhoc", "-S" + str(plist), str(sectask / "NativeSecTaskEntitlement")])
        result = execute("sectask-entitlement", sectask, "--dyld-cache", args.cache, "--dyld-start")
        check("sectask-reads-own-entitlements", result.returncode == 0 and
              result.stdout == "sample=1 missing=0\n", result.stdout + result.stderr[-600:])
        result = execute("iopolicy-absent", empty, "--dyld-cache", args.cache, "--dyld-start", "--", "iopolicy")
        check("low-space-policy-denied-without-entitlement", result.returncode == 0 and
              result.stdout == "low-space writes denied, policy=0\n", result.stdout + result.stderr[-500:])
        trust = ROOT / ".build/references/kernel-21D61/StaticTrustCache.img4"
        if trust.is_file():
            result = execute("iopolicy-unlisted", app, "--dyld-cache", args.cache, "--static-trust-cache", trust,
                             "--dyld-start", "--", "iopolicy")
            check("static-trust-required-for-adhoc-private-entitlement", result.returncode == 0 and
                  result.stdout == "low-space writes denied, policy=0\n", result.stdout + result.stderr[-500:])
            result = execute("iopolicy-invalid-trust-cache", app, "--dyld-cache", args.cache,
                             "--static-trust-cache", binary, "--dyld-start", "--", "iopolicy")
            check("wrong-static-trust-payload-rejected-before-entry", result.returncode == 3 and
                  "verified 21D61 trst payload" in result.stderr, result.stderr[-500:])
    unsigned = ROOT / ".build/native-tests/legacy/NativeHello.app"
    result = execute("unsigned-exec", unsigned, "--dyld-cache", args.cache, "--dyld-start", "--strict-signatures")
    check("missing-directory-rejected-before-exec", result.returncode == 3 and
          "missing CodeDirectory" in result.stderr, result.stderr[-500:])

    result = execute("development-status", dyld_app, "--dyld-cache", args.cache, "--dyld-start",
                     "--trace-kernel", "--", "signature-status")
    check("development-signed-status-and-no-team", result.returncode == 0 and
          # Development device profile: CS_GET_TASK_ALLOW (0x4) and 21D61 AMFI's
          # debuggable-app policy 0x15f (developer mode + get-task-allow).
          "csops status=20020005 team_rc=-1 team_errno=2" in result.stdout and
          "[amfi] dyld policy=0x15f" in result.stderr, result.stdout + result.stderr[-400:])
    # Fresh standalone fixture: retain executable instructions and invalidate
    # only the recorded header-page digest. The sample App remains read-only.
    with tempfile.TemporaryDirectory(dir=APP.parent) as tmp:
        fixture = Path(tmp) / "HeaderPageProbe"
        code = bytearray((dyld_app / "NativeDyld").read_bytes())
        command = 32
        for _ in range(struct.unpack_from("<I", code, 16)[0]):
            kind, size = struct.unpack_from("<II", code, command)
            if kind == 0x1d:
                blob = struct.unpack_from("<I", code, command + 8)[0]
                cd = blob + struct.unpack_from(">I", code, blob + 16)[0]
                assert struct.unpack_from(">I", code, cd)[0] == 0xfade0c02
                code[cd + struct.unpack_from(">I", code, cd + 16)[0]] ^= 1
                break
            command += size
        else:
            raise ValueError("missing sample CodeDirectory")
        fixture.write_bytes(code)
        result = execute("development-bad-header", fixture, "--exec-path", "/usr/libexec/HeaderPageProbe",
                         "--dyld-cache", args.cache, "--dyld-start", "--", "signature-status")
        check("development-invalid-header-executes-without-validity", result.returncode == 0 and
              "page hash mismatch first=0 count=1" in result.stderr and
              "csops status=00000000 team_rc=-1 team_errno=22" in result.stdout, result.stdout + result.stderr[-550:])

    # Construct a new two-page input with one correct full-page digest and
    # an incorrect partial-page digest. No existing executable is edited.
    with tempfile.TemporaryDirectory(dir=APP.parent) as tmp:
        bad = Path(tmp) / "BadPage.app"
        bad.mkdir()
        info_plist(bad, "BadPage")
        limit = 4096 + 37
        cd = struct.pack(">9I4BI", 0xfade0c02, 112, 0x20001, 2, 48, 44, 0, 2,
                         limit, 32, 2, 0, 12, 0) + b"bad\0"
        segment = struct.pack("<II16s4Q4I", 0x19, 72, b"__TEXT", 0x100000000, 16384, 0, limit, 5, 5, 0, 0)
        commands = segment + struct.pack("<4I", 0x1d, 16, limit, 112)
        code = (struct.pack("<8I", 0xfeedfacf, 0x0100000c, 0, 2, 2, len(commands), 0, 0) + commands).ljust(limit, b"\0")
        (bad / "BadPage").write_bytes(code + cd + hashlib.sha256(code[:4096]).digest() + bytes(32))
        result = execute("bad-page", bad, "--dyld-cache", args.cache, "--dyld-start", "--strict-signatures")
        check("incorrect-final-page-rejected", result.returncode == 3 and
              "CodeDirectory page hash mismatch at slot 1" in result.stderr, result.stderr[-500:])
        result = execute("standalone-bad-page", bad / "BadPage", "--exec-path", "/usr/libexec/BadPage",
                         "--dyld-cache", args.cache, "--dyld-start", "--strict-signatures")
        check("standalone-exec-rejects-incorrect-final-page", result.returncode == 3 and
              "CodeDirectory page hash mismatch at slot 1" in result.stderr, result.stderr[-500:])

    # The same two pages under a SHA1 CodeDirectory and an alternate SHA256
    # one. ubc_subr.c cs_validate_hash checks pages against csb_cd only, the
    # highest-ranked directory (SHA256): a wrong SHA1 page digest is never
    # read, a wrong SHA256 one rejects the page.
    for wrong, name in ((1, "sha1"), (2, "sha256")):
        with tempfile.TemporaryDirectory(dir=APP.parent) as tmp:
            bad = Path(tmp) / "BadPage.app"
            bad.mkdir()
            info_plist(bad, "BadPage")
            limit = 4096 + 37
            segment = struct.pack("<II16s4Q4I", 0x19, 72, b"__TEXT", 0x100000000, 16384, 0, limit, 5, 5, 0, 0)
            sizes = {1: (20, hashlib.sha1), 2: (32, hashlib.sha256)}
            length = 28 + sum(48 + 2 * size for size, _ in sizes.values())
            commands = segment + struct.pack("<4I", 0x1d, 16, limit, length)
            code = (struct.pack("<8I", 0xfeedfacf, 0x0100000c, 0, 2, 2, len(commands), 0, 0) + commands).ljust(limit, b"\0")
            directories = []
            for kind, (size, digest) in sizes.items():
                pages = [digest(code[:4096]).digest(), bytes(size) if kind == wrong else digest(code[4096:]).digest()]
                directories.append(struct.pack(">9I4BI", 0xfade0c02, 48 + 2 * size, 0x20001, 2, 48, 44, 0, 2,
                                               limit, size, kind, 0, 12, 0) + b"bad\0" + b"".join(pages))
            superblob = struct.pack(">7I", 0xfade0cc0, length, 2, 0, 28, 0x1000, 28 + len(directories[0]))
            (bad / "BadPage").write_bytes(code + superblob + b"".join(directories))
            result = execute(f"alternate-directory-bad-{name}-page", bad, "--dyld-cache", args.cache, "--dyld-start",
                             "--strict-signatures")
            if wrong == 1:
                # Admitted: dyld runs and stops at the missing platform load command.
                check("page-hashes-use-highest-ranked-directory-only", result.returncode != 3 and
                      "page hash mismatch" not in result.stderr and "Library not loaded" in result.stderr,
                      result.stderr[-500:])
            else:
                check("highest-ranked-directory-page-mismatch-rejected", result.returncode == 3 and
                      "CodeDirectory page hash mismatch at slot 1" in result.stderr, result.stderr[-500:])

    missing = REPORTS / "absent-dyld-bootstrap"
    if missing.exists():
        raise RuntimeError(f"negative test path must not exist: {missing}")
    result = execute("missing-bootstrap", sample, "--dyld-cache", args.cache, "--dyld-start", "--dyld-bootstrap", missing)
    check("missing-bootstrap-is-explicit", result.returncode == 3 and "missing on-disk /usr/lib/dyld" in result.stderr,
          result.stderr[-500:])
    result = execute("invalid-bootstrap", sample, "--dyld-cache", args.cache, "--dyld-start", "--dyld-bootstrap",
                     sample / "NativeHello")
    check("app-cannot-replace-dyld", result.returncode == 3 and "on-disk MH_DYLINKER" in result.stderr,
          result.stderr[-500:])
    patched = args.cache.parent / "dyld.dopamine"
    if patched.is_file():
        result = execute("mismatched-bootstrap", sample, "--dyld-cache", args.cache, "--dyld-start", "--dyld-bootstrap", patched)
        check("mismatched-dyld-uuid-is-rejected", result.returncode == 3 and "UUID does not match" in result.stderr,
              result.stderr[-500:])
    result = execute("reject-enosys", sample, "--dyld-cache", args.cache, "--dyld-start", "--syscall-enosys")
    check("exec-rejects-enosys-mode", result.returncode == 2, result.stderr.strip())


if __name__ == "__main__":
    raise SystemExit(main())
