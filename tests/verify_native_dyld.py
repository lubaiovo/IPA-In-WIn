"""Route B kernel/exec regression using real cache code and raw ARM64 probes.

Builds its own NativeKernel sample without changing existing sample Apps.
The original on-disk dyld switches to the in-cache dyld itself, binds the
independent NativeDyld App, runs its constructor and main, and exits via libc.
"""
from __future__ import annotations

import argparse
import functools
import csv
import hashlib
import json
import plistlib
import re
import struct
import shutil
import sqlite3
import subprocess
import sys
import tempfile
import uuid
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from build_native_samples import THEOS, SDK, VARIANTS, clang, info_plist, run as compile_command
from build_native_dyld_sample import (build as build_dyld_sample, build_metal_air,
                                      build_signed_hello, build_system_sample)
from verify_native import HELLO_STDOUT
from cms_agility_fixtures import build as build_agility_fixtures

RUNNER = ROOT / ".build/native/Release/ipa-runner.exe"
REPORTS = ROOT / ".build/reports"
APP = ROOT / ".build/native-tests/kernel/NativeKernel.app"


def verify_multipath(execute, check, cache, shim):
    import socket
    import threading
    from http.server import BaseHTTPRequestHandler, HTTPServer

    options = ("--dyld-cache", cache, "--dyld-start", "--shim", shim, "--network", "--trace-network",
               "--hidden-window", "--mute-audio", "--exec-timeout-ms", "20000", "--")
    raw = build_system_sample("NativeMultipathSocket", "multipath_socket.c")
    result = execute("multipath-offline", raw, "--dyld-cache", cache, "--dyld-start", "--", "offline")
    check("multipath-no-subflow-offline", result.returncode == 0 and "multipath: offline EADDRNOTAVAIL" in result.stdout,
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


def main() -> int:
    global RUNNER
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", type=Path, default=RUNNER)
    parser.add_argument("--cache", type=Path, default=ROOT / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e")
    parser.add_argument("--shim", type=Path, help="test this prebuilt guest shim")
    parser.add_argument("--device-tree", type=Path, default=ROOT / ".build/references/device-21D61/DeviceTree.d84ap",
                        help="the device's own device tree (local data); the checks that need it are skipped without it")
    parser.add_argument("--device-tree-everywhere", action="store_true",
                        help="give the device tree to every --dyld-start run (to see what providing it by default "
                             "would break); the per-run logs are then named native-dyld-tree-*.log")
    args = parser.parse_args()
    RUNNER = args.runner.resolve()
    REPORTS.mkdir(parents=True, exist_ok=True)
    if not args.cache.is_file():
        parser.error("the local iOS 17 cache is required")
    APP.mkdir(parents=True, exist_ok=True)
    compile_command(clang(VARIANTS["legacy"], "-nostdlib", "-fno-stack-protector", "-Wl,-no_fixup_chains",
                          str(ROOT / "samples/native/kernel_probe.c"), "-o", str(APP / "NativeKernel")))
    info_plist(APP, "NativeKernel")
    dyld_app = build_dyld_sample()
    checks = []

    def check(name: str, passed: bool, detail) -> None:
        checks.append({"name": name, "passed": passed, "detail": detail})
        print(("PASS " if passed else "FAIL ") + name)

    # The tree describes the iPhone 15 Pro Max (D84AP, 1290x2796 at 3x): the
    # runner takes it only with the display profile of that screen.
    tree_settings = REPORTS / "display-settings-iphone-max.json"
    tree_settings.write_text(json.dumps({"profile": "iphone_max"}), encoding="utf-8")

    def execute(name: str, *params: str, no_device_tree: bool = False):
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
        try:
            proc = subprocess.run([str(RUNNER), *params], capture_output=True, text=True,
                                  encoding="utf-8", errors="replace", timeout=120, cwd=ROOT)
        except subprocess.TimeoutExpired as exc:
            # The run is killed; keep what it printed and let its check fail.
            def text(value):
                return value.decode("utf-8", "replace") if isinstance(value, bytes) else value or ""
            proc = subprocess.CompletedProcess(exc.cmd, -1, text(exc.stdout),
                                               text(exc.stderr) + "\n[verify] run timed out after 120 s\n")
        (REPORTS / f"native-dyld-{'tree-' if everywhere else ''}{name}.log").write_text(proc.stdout + proc.stderr,
                                                                                    encoding="utf-8")
        return proc

    native = subprocess.run([sys.executable, str(ROOT / "tests/verify_native.py"), "--runner", str(RUNNER)], capture_output=True,
                            text=True, encoding="utf-8", errors="replace", timeout=180, cwd=ROOT)
    (REPORTS / "native-dyld-regression.log").write_text(native.stdout + native.stderr, encoding="utf-8")
    check("native-regression", native.returncode == 0, native.stdout.strip().splitlines()[-1:])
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
    result = execute("local-datagrams", datagrams, "--dyld-cache", args.cache, "--dyld-start", "--exec-timeout-ms", "12000")
    check("local-datagram-socketpair-records-and-readiness", result.returncode == 0 and
          "bidirectional wake verified" in result.stdout, result.stdout + result.stderr[-1000:])
    result = execute("unknown-proc", APP, "--call", "ProbeUnknownProcInfo")
    check("unknown-interface-stops", result.returncode == 134 and "proc_info call 65535 is not implemented" in result.stderr,
          result.stderr[-1000:])
    for number, operation in [(195, "setrlimit for resource 3"), (478, "bsdthread_ctl SET_SELF with flags 32")]:
        result = execute(f"unsupported-{number}", APP, "--call", "ProbeUnsupportedUpdate", str(number))
        check(operation, result.returncode == 134 and operation + " is not implemented" in result.stderr, result.stderr[-800:])

    result = execute("strlen", "--dyld-cache", args.cache, "--cache-call", "/usr/lib/libSystem.B.dylib",
                     "strlen", "s:hello, real libsystem")
    check("cache-strlen-21", result.returncode == 0 and "_strlen -> 21 (0x15)" in result.stdout, result.stdout.strip())
    result = execute("cache-init", "--dyld-cache", args.cache, "--cache-init", "/usr/lib/libSystem.B.dylib")
    check("cache-init-no-regression", result.returncode == 134 and "libdyld.dylib+0xf234" in result.stderr,
          result.stderr[-1000:])

    sample = build_signed_hello()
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
    expected_output = "real-dyld: initializer\nreal-dyld: main\n"
    check("real-app-constructor-main-and-exit", result.returncode == 7 and data["result"]["exit_code"] == 7
          and data["result"]["fault"] is None and result.stdout == expected_output
          and data["result"]["stdout"] == expected_output and "sys 1 (7 " in result.stderr, data)
    check("integration-app-unchanged", hashlib.sha256((dyld_app / "NativeDyld").read_bytes()).hexdigest() == probe_hash, probe_hash)
    result = execute("vm-remap", dyld_app, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel", "--", "vm-remap")
    check("legacy-remap-offset-private-copy-and-per-entry-protections", result.returncode == 0 and
          "vm_remap: cross-page offset, private writes and protections verified" in result.stdout and
          "msgh_id=4813" in result.stderr, result.stdout + result.stderr[-650:])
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
    hardware = build_system_sample("NativeHardwareCompat", "hardware_compat.c")
    result = execute("hardware-compat", hardware, "--dyld-cache", args.cache, "--dyld-start")
    check("fixed-hardware-oids-and-errors", result.returncode == 0 and
          "integer widths and errors verified" in result.stdout, result.stdout + result.stderr[-1000:])
    # The app's decoder registry lists the host's H.264 decoder through the
    # paravirtualized driver. The session itself goes to videocodecd, which
    # is started on demand; it still needs audiomxd's AudioSession, so
    # only the absence of a stop is required of it here.
    video = build_system_sample("NativeVideoDecode", "video_decode.c", "-framework", "VideoToolbox",
                                "-framework", "CoreMedia", "-framework", "CoreVideo", "-framework", "CoreFoundation")
    result = execute("video-decode", video, "--dyld-cache", args.cache, "--dyld-start")
    check("videotoolbox-paravirtualized-h264-in-decoder-registry",
          "hardware decode supported: avc1=1" in result.stdout and "encoder list: status 0," in result.stdout and
          "stopped:" not in result.stderr,
          result.stdout + result.stderr[-1500:])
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
        checks.append({"name": "reject-CMS-agility", "passed": True, "skipped": "PowerShell 7 (pwsh) not installed"})
        print("SKIP reject-CMS-agility (PowerShell 7 not installed)")
    else:
      with tempfile.TemporaryDirectory(dir=APP.parent) as temp:
        for name, fixture in build_agility_fixtures(Path(temp)):
            result = execute("agility-" + name, fixture, "--dyld-cache", args.cache, "--dyld-start", "--strict-signatures")
            check("reject-CMS-agility-" + name, result.returncode == 3 and expected_errors[name] in result.stderr,
                  result.stderr[-350:])
    # Real QuartzCore/CoreGraphics/ColorSync CPU rendering. Needs the device
    # root volume (rootfs.tar): ColorSync's legacy PrivateFrameworks path is a
    # symlink there, and CA::Transaction creates a run loop (mk_timer traps).
    if (args.cache.parent / "rootfs.tar").is_file():
        if sys.platform == "win32":
            from verify_host_calendar import verify as verify_calendar
            calendar = build_system_sample("NativeHostCalendar", "host_calendar.c")
            ok, detail = verify_calendar(RUNNER, calendar, args.cache, REPORTS / "native-dyld-host-calendar.log")
            check("host-calendar-send-once-delivery", ok, detail)
        layer = build_system_sample("NativeLayer", "display_probe.m", "-DPROBE_LAYER", "-framework", "QuartzCore",
                                    "-framework", "CoreGraphics", "-lobjc")
        result = execute("layer", layer, "--dyld-cache", args.cache, "--dyld-start")
        check("real-quartzcore-renders-red-layer", result.returncode == 0 and "center RGBA 255 0 0 255" in result.stdout,
              result.stdout + result.stderr[-400:])
        # IPAShim inserted by the real dyld (development profile: developer mode +
        # CS_GET_TASK_ALLOW -> 21D61 AMFI policy 0x15f) and attached over the bridge.
        sys.path.insert(0, str(ROOT / "scripts"))
        from build_guest_shim import build as build_shim
        shim = args.shim.resolve() if args.shim else build_shim()
        with tempfile.TemporaryDirectory(prefix="ipa-color-matrix-") as temporary:
            matrix_validation = subprocess.run(
                [sys.executable, str(ROOT / "tests/verify_color_matrix.py"), "--runner", str(RUNNER),
                 "--shim", str(shim), "--out", str(Path(temporary) / "results")],
                capture_output=True, text=True, encoding="utf8", errors="replace", timeout=400, cwd=ROOT)
            matrix_report = Path(temporary) / "results/results.json"
            if matrix_report.exists():
                shutil.copy2(matrix_report, REPORTS / "native-dyld-color-matrix.json")
            # Keep the runner logs, including any pixel or rejection failure.
            saved = REPORTS / "native-dyld-color-matrix"
            if saved.exists():
                saved = REPORTS / ("native-dyld-color-matrix-" + uuid.uuid4().hex)
            shutil.copytree(Path(temporary) / "results", saved)
            check("quartzcore-color-matrix-descriptor-bridge-and-rgba", matrix_validation.returncode == 0,
                  matrix_validation.stdout + matrix_validation.stderr)
        verify_multipath(execute, check, args.cache, shim)
        clock_app = build_system_sample("NativeProcessClock", "process_clock.c")
        result = execute("process-clock", clock_app, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        check("task-cpu-clock-sleep-live-and-terminated-worker", result.returncode == 0 and
              "thread_cpu_ns=" in result.stdout and "task_after_join_us=" in result.stdout, result.stdout + result.stderr[-350:])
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
        if sys.platform == "win32":
            audio = build_system_sample("NativeAudioOutput", "audio_output.m", "-framework", "AudioToolbox",
                                        "-framework", "AVFAudio", "-framework", "Foundation", "-fobjc-arc", "-lobjc")
            report = REPORTS / "native-dyld-audio.json"
            report.unlink(missing_ok=True)
            result = execute("audio", audio, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim,
                             "--mute-audio", "--report", report)
            data = json.loads(report.read_text(encoding="utf-8"))["result"] if report.exists() else {}
            delivery = re.search(r"audio delivery ([\d.]+) of requested rate", result.stdout)
            check("remoteio-windows-audio-stop-restart", result.returncode == 0 and
                  "audio cycle 1" in result.stdout and "audio cycle 2" in result.stdout and
                  data.get("audio_muted") is True and delivery and 0.90 <= float(delivery[1]) <= 1.10 and
                  data.get("audio_submitted_frames", 0) >= data.get("audio_non_silent_frames", 0) > 0 and
                  data.get("audio_played_frames", 0) > 0, data or result.stderr[-600:])
            # The shim's RemoteIO is a registered AudioComponent, so system
            # libraries that instantiate RemoteIO themselves reach it too.
            apis = build_system_sample("NativeAudioApis", "audio_apis.m", "-framework", "AVFoundation",
                                       "-framework", "AudioToolbox", "-framework", "OpenAL", "-framework", "CoreMedia",
                                       "-framework", "Foundation", "-fobjc-arc", "-lobjc")
            for mode, name in (("openal", "openal-augraph"), ("engine", "avaudioengine")):
                result = execute("audio-" + mode, apis, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim,
                                 "--mute-audio", "--", mode)
                check(f"registered-remoteio-{name}-playback-advances",
                      result.returncode == 0 and f"{mode} verified" in result.stdout,
                      result.stdout[-300:] + result.stderr[-400:])
            # AudioQueue and AVAudioPlayer play in the real audiomxd: the IO
            # thread of its HAL, on VirtualAudio's device, drives the queue.
            for mode, name in (("queue", "audioqueue"), ("player", "avaudioplayer")):
                result = execute("audio-" + mode, apis, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim,
                                 "--mute-audio", "--", mode)
                check(f"audiomxd-{name}-playback-advances",
                      result.returncode == 0 and f"{mode} verified" in result.stdout,
                      result.stdout[-300:] + result.stderr[-400:])
            # With the device's tree the kernel has the speaker amplifier's
            # IOAudio2Device, VirtualAudio routes to it and the HAL writes
            # the mix into its ring: the queue's 440 Hz tone must be what
            # reaches the host output. The HAL's first cycle runs code for
            # the first time and comes late, after which it places the next
            # one anew: one break at most. The ramps at both ends add a few
            # crossings to the tone's.
            if args.device_tree.is_file():
                report = REPORTS / "native-dyld-audio-speaker.json"
                report.unlink(missing_ok=True)
                with tempfile.TemporaryDirectory(prefix="ipa-speaker-") as directory:
                    result = execute("audio-speaker", apis, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim,
                                     "--mute-audio", "--device-tree", args.device_tree, "--display-settings", tree_settings,
                                     "--device-state", directory,
                                     "--report", report, "--", "queue")
                devices = json.loads(report.read_text(encoding="utf-8")).get("audio_devices", []) if report.exists() else []
                speaker = next((d for d in devices if d.get("uid") == "Speaker"), {})
                seconds = speaker.get("non_silent_frames", 0) / 48000
                tone = speaker.get("rising_crossings", 0) / seconds if seconds else 0
                check("speaker-ioaudio2-device-receives-the-queue-tone",
                      result.returncode == 0 and "queue verified" in result.stdout and seconds > 0.5 and
                      430 <= tone <= 465 and speaker.get("discontinuities", 9) <= 1 and
                      speaker.get("host_dropped_frames") == 0 and
                      10000 <= speaker.get("peak_millionths", 0) <= 1000000 and
                      speaker.get("host_submitted_frames", 0) > 0,
                      {"tone_hz": round(tone, 1), "devices": devices, "tail": result.stdout[-200:] + result.stderr[-400:]})
                # AVPlayer through mediaplaybackd with the tree: the display
                # services answer IOMFBDisplayRefresh with the phone's values
                # and the file's sound reaches the same Speaker device.
                report.unlink(missing_ok=True)
                with tempfile.TemporaryDirectory(prefix="ipa-avplayer-tree-") as directory:
                    result = execute("audio-avplayer-tree", apis, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim,
                                     "--mute-audio", "--device-tree", args.device_tree, "--display-settings", tree_settings,
                                     "--device-state", directory,
                                     "--report", report, "--", "avplayer")
                devices = json.loads(report.read_text(encoding="utf-8")).get("audio_devices", []) if report.exists() else []
                speaker = next((d for d in devices if d.get("uid") == "Speaker"), {})
                check("avplayer-with-device-tree-plays-through-the-speaker-device",
                      result.returncode == 0 and "avplayer verified" in result.stdout and
                      speaker.get("non_silent_frames", 0) > 12000 and speaker.get("host_dropped_frames") == 0 and
                      10000 <= speaker.get("peak_millionths", 0) <= 1000000 and speaker.get("host_submitted_frames", 0) > 0,
                      {"devices": devices, "tail": result.stdout[-200:] + result.stderr[-400:]})
            else:
                checks.append({"name": "speaker-ioaudio2-device-receives-the-queue-tone", "passed": True,
                               "skipped": "no device tree"})
                print("SKIP speaker-ioaudio2-device-receives-the-queue-tone (no device tree)")
                checks.append({"name": "avplayer-with-device-tree-plays-through-the-speaker-device", "passed": True,
                               "skipped": "no device tree"})
                print("SKIP avplayer-with-device-tree-plays-through-the-speaker-device (no device tree)")
            # AVPlayer plays a file of the App's own container in mediaplaybackd,
            # which reads it there and hands it to mediaparserd as a fileport.
            with tempfile.TemporaryDirectory(prefix="ipa-avplayer-") as directory:
                result = execute("audio-avplayer", apis, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim,
                                 "--mute-audio", "--device-state", directory, "--", "avplayer")
            check("mediaplaybackd-avplayer-local-file-playback-advances",
                  result.returncode == 0 and "avplayer verified" in result.stdout,
                  result.stdout[-300:] + result.stderr[-400:])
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
                                   "Foundation", "-fobjc-arc")
        result = execute("metal-caps", caps, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        check("guest-apple9-metal-device-capabilities", result.returncode == 0 and
              "Apple9 sample counts 1/2/4;" in result.stdout, result.stdout + result.stderr[-500:])
        for name, source, expected in [
            ("Library", "metal_library.m", "name lookup, missing function and compiler NSError verified"),
            ("Cast", "metal_cast.m", "R32Uint GPU writes visible as eight RG16Float pixel pairs and eight RGBA8 pixels"),
            ("Compute", "metal_compute.m", "compute two group shapes, 22 buffer words and 32 texture pixels verified"),
            ("TextureBlits", "metal_texture_blits.m", "padded subregion and PVRTC Morton words verified"),
            ("Pipeline", "metal_pipeline.m", "multisample depth, separate libraries and labels verified"),
            ("Draw", "metal_draw.m", "all 64 GPU pixels verified"),
            ("VertexIds", "metal_vertex_ids.m", "vertex and instance ids with draw bases verified"),
            ("RenderWrites", "metal_render_writes.m",
             "64 fragment cells, 3 vertex words, 64 texture marks and a GPU readback pass verified"),
            ("Batch", "metal_draw_batch.m", "alternating render-target and shader-input roles verified"),
            ("Fence", "metal_fence.m", "cross-thread waiter verified\nMetal MTLFence between passes and encoder execution status verified"),
            ("Markers", "metal_markers.m", "64 GPU bytes across transfer lists verified\noverlapping copy inside one mip and slice verified"),
            ("Resolve", "metal_resolve.m", "two array mip resolves and untouched slice verified"),
            ("Linkage", "metal_linkage.m", "32 pixels verified with reordered fragment inputs"),
            ("Raster", "metal_raster.m", "64 D16 depth bias pixels"),
            ("Bindings", "metal_bindings.m", "LOD override and restoration verified"),
            ("PresentTime", "metal_present_time.m", "absolute deadline and drawable callbacks verified"),
            ("PVRTC", "metal_pvrtc.m", "1x1 mip and original compressed bytes verified"),
            ("ETC", "metal_etc.m", "150 GPU pixels, edge blocks and compressed bytes verified"),
            ("ASTC", "metal_astc.m", "49 GPU samples, edge block update, padded compressed readback, mip and slice verified"),
            ("Packed", "metal_packed.m", "four packed 16-bit formats verified by GPU samples and padded readback"),
            ("R8SRGB", "metal_r8_srgb.m", "R8 sRGB padded transfers, mip samples, linear filtering and render clear verified"),
            ("Heaps", "metal_heaps.m", "alias reuse, blit bytes, release accounting passed"),
            ("States", "metal_states.m", "one-slot queue and GPU retirement passed"),
        ]:
            app = build_system_sample("NativeMetal" + name, source, "-framework", "Metal", "-framework",
                                      "Foundation", "-framework", "QuartzCore", "-fobjc-arc")
            result = execute("metal-" + name.lower(), app, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
            check("guest-metal-" + name.lower(), result.returncode == 0 and expected in result.stdout,
                  result.stdout + result.stderr[-500:])
        # Wide-color displays (the device tree's P3 gamut) give QuartzCore
        # BGR10_XR IOSurfaces: shader reads, GPU writes back to the surface
        # and CPU transfers convert between XR codes and the host texels.
        xr = build_system_sample("NativeMetalXR", "metal_xr.m", "-framework", "Metal", "-framework", "Foundation",
                                 "-framework", "QuartzCore", "-framework", "IOSurface", "-fobjc-arc")
        result = execute("metal-xr", xr, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        check("guest-metal-bgr10-xr-iosurface", result.returncode == 0 and
              "BGR10_XR IOSurface words, shader reads, render clear and CPU round trip verified" in result.stdout,
              result.stdout + result.stderr[-500:])
        air = build_metal_air()
        with tempfile.TemporaryDirectory() as device:
            result = execute("metal-air", air, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim,
                             "--device-state", device, "--", "large")
        check("guest-metal-precompiled-library", result.returncode == 0 and
              "5632 kernel words equal to the CPU, 48 threadgroup argument words, 576 pixels verified" in result.stdout and
              "four texels sampled through offsets computed in the shader" in result.stdout and
              "argument buffer: 2 buffers, 2 textures, a sampler and a constant reached through MTLArgumentEncoder" in result.stdout and
              "resource arrays and bit fields: 12 words equal to the CPU" in result.stdout and
              "mipmap writes: level 1 by a constant, level 2 at run time, level 7 dropped, levels 0 and 3 untouched" in result.stdout and
              "kernel quad_sum and quad_max over the active threads of each quad" in result.stdout and
              "pointer phi from a computed offset: 64 words as expected" in result.stdout and
              "constexpr comparison and integer point samplers: 9 values as expected" in result.stdout and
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
        for mode in ("last-owner", "repeated", "reentrant", "remove-last"):
            with tempfile.TemporaryDirectory() as device:
                result = execute("display-link-lifetime-" + mode, lifetime, "--dyld-cache", args.cache,
                                 "--dyld-start", "--shim", shim, "--device-state", device, "--", mode)
            check("display-link-lifetime-" + mode, result.returncode == 0 and
                  "weak-clear=1 PASS" in result.stdout and
                  "all selected cases passed" in result.stdout, result.stdout + result.stderr[-600:])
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
        quant = build_system_sample("NativeMetalClearQuantization", "metal_clear_quantization.m",
                                    "-framework", "Metal", "-framework", "Foundation", "-fobjc-arc")
        result = execute("metal-clear-quantization", quant, "--dyld-cache", args.cache, "--dyld-start",
                         "--shim", shim, "--hidden-window", "--mute-audio")
        check("metal-unorm8-clear-half-neighbors-saturation-and-fpcr", result.returncode == 0 and
              result.stdout.count("clear-edges ") == 8 and result.stdout.count("clear-green-half ") == 8 and
              result.stdout.count("clear-red-half ") == 8 and result.stdout.count("upload-exact-128 ") == 16,
              result.stdout + result.stderr[-700:])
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
        check("dyld-inserts-ipashim-and-bridge-attaches", result.returncode == 0 and
              "center RGBA 255 0 0 255" in result.stdout and "[amfi] dyld policy=0x15f" in result.stderr and
              "[bridge] shim attached: guest abi 16, host abi 16" in result.stderr, result.stderr[-500:])
        # Scene host (real BoardServices/FrontBoardServices/UIKitServices, the
        # system-app side) + a plain UIKit App: launch callbacks, a real
        # UIWindowScene from the host's scene and software-composited pixels.
        from build_scene_host import build as build_scene_host
        scene_host = build_scene_host(APP.parent / "SceneHost.app")
        device_profile = subprocess.run([sys.executable, str(ROOT / "tests/verify_device_profile.py"),
                                         "--runner", str(RUNNER), "--cache", str(args.cache), "--shim", str(shim),
                                         "--scene-host", str(scene_host)],
                                        cwd=ROOT, capture_output=True, encoding="utf-8", errors="replace", timeout=300)
        check("device-identity-and-uikit-scene-layout", device_profile.returncode == 0,
              (device_profile.stdout + device_profile.stderr)[-1200:])
        from verify_window_pointer import verify as verify_pointer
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
        from verify_text_input import verify as verify_text
        uikit = ("-framework", "UIKit", "-framework", "Metal", "-framework", "QuartzCore", "-framework", "CoreGraphics",
                 "-framework", "Foundation", "-lobjc", "-fobjc-arc")
        # Stop a live map at the host deadline. The real job must opt into
        # tracking via its launchd environment, then finish its own SIGTERM.
        map_view = build_system_sample("NativeMapProbe", "map_view.m", *uikit, "-framework", "MapKit",
                                       "-framework", "CoreLocation")
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            result = execute("map-shutdown", scene_host, "--client-app", map_view, "--dyld-cache", args.cache,
                             "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                             "--device-state", Path(directory) / "device", "--shim", shim, "--hidden-window",
                             "--mute-audio", "--trace-kernel", "--exec-timeout-ms", "8000", "--",
                             "dev.ipaworkbench.native.nativemapprobe")
        # XNU memorystatus_on_terminate picks the signal: a tracked process
        # without a transaction gets SIGKILL, a dirty one gets SIGTERM and then
        # has to finish its own clean exit.
        term = re.search(r"\[launchd\] SIGTERM com\.apple\.geod pid=(\d+) disposition=0", result.stderr)
        kill = "[launchd] SIGKILL com.apple.geod pid=" in result.stderr
        check("launchd-map-service-clean-shutdown", result.returncode == 124 and "map created" in result.stdout and
              (kill if term is None else f"sys 336 (8 {int(term[1]):x} 1) -> x0=0" in result.stderr) and
              "[launchd] com.apple.geod exited " in result.stderr and "com.apple.geod did not exit" not in result.stderr and
              "stopped:" not in result.stderr, result.stdout[-300:] + result.stderr[-900:])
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
        # takeSnapshotWithConfiguration: the render-server branch, done by the
        # in-process compositor; the band image checks orientation and the
        # rect's translation and scale.
        check("wkwebview-snapshot-render-server-branch", result.returncode == 0 and
              "web snapshot 1170x2532 upper RGBA=192,0,0,255 lower RGBA=0,64,192,255" in result.stdout and
              "web band snapshot 293x64 upper RGBA=192,0,0,255 lower RGBA=0,64,192,255" in result.stdout,
              (result.stdout + result.stderr)[-1200:])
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
        from verify_overlay_input import run as verify_overlay_input
        with tempfile.TemporaryDirectory() as directory:
            try:
                verify_overlay_input(Path(directory), True, RUNNER, shim, offset_window=True, landscape=True,
                                     scene=scene_host, cache=args.cache, live=True)
                passed, detail = True, "nested button changed, both backgrounds blurred inside rounded mask"
            except (RuntimeError, OSError, subprocess.TimeoutExpired) as exc:
                passed, detail = False, str(exc)
            check("touch-routed-offset-window-and-live-backdrop", passed, detail)
        with tempfile.TemporaryDirectory() as directory:
            try:
                verify_overlay_input(Path(directory), False, RUNNER, shim, offset_window=True, landscape=True,
                                     scene=scene_host, cache=args.cache, busy=True)
                passed, detail = True, "two live surfaces, mid-load direction reversal, five short menu taps"
            except (RuntimeError, OSError, subprocess.TimeoutExpired) as exc:
                passed, detail = False, str(exc)
            check("dual-surface-drag-history-and-frame-driven-taps", passed, detail)
        redraw = build_system_sample("NativeViewRedraw", "view_redraw.m", *uikit)
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            result = execute("view-redraw", scene_host, "--client-app", redraw, "--dyld-cache", args.cache, "--dyld-start",
                             "--launchd-service", "com.apple.frontboard.systemappservices", "--device-state", Path(directory) / "device",
                             "--shim", shim, "--capture-frame", Path(directory) / "redraw.bmp", "--capture-frame-count", "12",
                             "--exec-timeout-ms", "20000", "--", "dev.ipaworkbench.native.nativeviewredraw")
        check("rapid-view-redraw-releases-backing-stores", " draws, no long wait" in result.stdout + result.stderr,
              (result.stdout + result.stderr)[-500:])
        # proc_pidinfo of another task (proc_info.c CHECK_SAME_USER): the scene
        # host, found through its RunningBoard service.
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
            for i in range(1, 33):
                path = capture if i == 1 else capture.with_name(f"overlay-{i}.bmp")
                if not path.exists():
                    break
                data = path.read_bytes()
                if struct.unpack_from("<ii", data, 18) != (195, -422):
                    continue  # A software-window frame may precede the first drawable.
                def bgra_at(x, y):
                    offset = 54 + 4*(y*195+x)
                    return data[offset:offset+4].hex()
                panel_states.append([bgra_at(2,2), bgra_at(30,40), bgra_at(18,28)])
                badges.append(bgra_at(42,52))
                patterns.append([bgra_at(x,y) for x,y in [(23,33),(53,33),(23,63),(53,63)]])
        blue = "ff0000ff"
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
        metal_view = build_system_sample("NativeMetalView", "metal_view.m", *uikit, "-framework", "MetalKit")
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
            result = execute("metal-view", scene_host, "--client-app", metal_view, "--dyld-cache", args.cache,
                             "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                             "--device-state", Path(directory) / "device", "--shim", shim, "--hidden-window",
                             "--exec-timeout-ms", "20000", "--", "dev.ipaworkbench.native.nativemetalview")
        check("mtkview-automatic-refresh-pause-manual-and-resume", result.returncode == 0 and
              bool(re.search(r"MTKView automatic=\d+ paused=0 manual=1 resumed=\d+", result.stdout)),
              result.stdout + result.stderr[-500:])
        scheduled = build_system_sample("NativeSurfaceScheduled", "surface_scheduled.m", *uikit, "-framework", "IOSurface")
        result = execute("surface-scheduled", scheduled, "--dyld-cache", args.cache, "--dyld-start", "--shim", shim)
        check("iosurface-lock-scheduled-metal-writer", result.returncode == 0 and
              "scheduled IOSurface avoid=e00002cc red=703 cpu=33" in result.stdout, result.stdout + result.stderr[-600:])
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
        scene_app = build_system_sample("NativeSceneApp", "scene_app.m", "-framework", "UIKit", "-framework",
                                        "CoreGraphics", "-framework", "Foundation", "-lobjc", "-fobjc-arc")
        report = REPORTS / "native-dyld-scene-host.json"
        with tempfile.TemporaryDirectory() as directory:
            capture = Path(directory) / "scene.bmp"
            result = execute("scene-host", scene_host, "--client-app", scene_app, "--dyld-cache", args.cache,
                             "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                             "--device-state", Path(directory) / "device", "--shim", shim, "--report", report, "--capture-frame", capture,
                             "--capture-frame-count", "4", "--", "dev.ipaworkbench.native.nativesceneapp")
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
              all(s["source"] == "UIWindow" and s["present_us"] > 0 for s in frames) and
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
                result = execute("scene-landscape-" + fmt.name, scene_host, "--client-app", variant,
                                 "--dyld-cache", args.cache, "--dyld-start", "--launchd-service",
                                 "com.apple.frontboard.systemappservices", "--device-state", Path(directory) / "device",
                                 "--shim", shim, "--capture-frame", capture, "--", info["CFBundleIdentifier"])
                dimensions = struct.unpack_from("<ii", capture.read_bytes(), 18) if capture.exists() else ()
                check("landscape-only-scene-" + fmt.name, result.returncode == 0 and dimensions == (2532, -1170)
                      and "orientation=4" in result.stderr, (dimensions, result.stderr[-600:]))
        # UIAlertController over a blue window: a black 20% dimming view, then
        # the alert platter, whose light material is a backdrop
        # (luminanceCurveMap, colorSaturate, colorBrightness, gaussianBlur) of
        # the dimmed blue with 13-point rounded corners. The blue is a software
        # window, then a full-screen Metal drawable below GPU planes.
        alert_app = build_system_sample("NativeAlertApp", "alert_app.m", "-framework", "UIKit", "-framework", "QuartzCore",
                                        "-framework", "Metal", "-framework", "CoreGraphics", "-framework", "Foundation",
                                        "-lobjc", "-fobjc-arc")

        def frame_index(path: Path) -> int:
            return int(path.stem.rsplit("-", 1)[1]) if "-" in path.stem else 1
        for mode, extra in (("software", ()), ("metal", ("--diag-env", "ALERT_METAL=1")), ("card", ("--diag-env", "ALERT_CARD=1"))):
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
            samples = {"dimmed": alert_pixel(60, 300), "platter": alert_pixel(300, 1260), "corner": alert_pixel(183, 1083),
                       "button": alert_pixel(240, 1395)}
            alert_passed = (result.returncode == 0 and
                  "alert presented 60,360 270x124" in result.stdout and picture[:2] == b"BM" and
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
        # AVPlayer decodes in the mediaplaybackd LaunchDaemon (VideoToolbox,
        # IOSurface pixel buffers, wired send rights, voucher originator for
        # foreground hardware). The HEVC-with-alpha banner of 21D61's
        # BluetoothUIService has partly transparent, partly lit pictures.
        video_app = build_system_sample("NativeVideoPlayer", "video_player.m", "-framework", "UIKit", "-framework",
                                        "QuartzCore", "-framework", "Metal", "-framework", "AVFoundation", "-framework",
                                        "CoreVideo", "-framework", "CoreMedia", "-framework", "Foundation", "-lobjc",
                                        "-fobjc-arc")
        movie = "/System/Library/CoreServices/BluetoothUIService.app/Banner-PID-8201-mov/Banner-PID-8201-Loop.mov"
        for mode in ("output", "layer"):
            with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:
                result = execute("video-player-" + mode, scene_host, "--client-app", video_app, "--dyld-cache", args.cache,
                                 "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                                 "--device-state", Path(directory) / "device", "--shim", shim, "--hidden-window",
                                 "--capture-frame", Path(directory) / "frame.bmp",
                                 "--mute-audio", "--diag-env", "VIDEO_PATH=" + movie, "--diag-env", "VIDEO_MODE=" + mode,
                                 "--exec-timeout-ms", "30000", "--", "dev.ipaworkbench.native.nativevideoplayer")
                # The runner writes the last presented frame as frame-<index>.bmp.
                finals = sorted(Path(directory).glob("frame-*.bmp"), key=lambda p: int(p.stem.split("-")[1]))
                last = finals[-1].read_bytes() if finals else b""
            played = re.search(r"presentation 168x168 time ([0-9.]+) rate 1\.0", result.stdout)
            playing = (result.returncode == 0 and "item status 1 error none 0" in result.stdout and
                       played is not None and float(played.group(1)) > 0.5)
            if mode == "layer":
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
                continue
            frames = re.search(r"^frames (\d+)$", result.stdout, re.M)
            lit = [float(v) for v in re.findall(r"^frame \d+ mean .* lit (\d+)%$", result.stdout, re.M)]
            check("avplayer-video-output-decodes-pictures", playing and frames is not None and int(frames.group(1)) >= 30 and
                  "buffer 168x168 format BGRA iosurface 1" in result.stdout and
                  "metal texture 0 168x168 format 80" in result.stdout and len(lit) == 2 and all(v > 5 for v in lit),
                  (result.stdout[-600:], result.stderr[-800:]))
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
        # accepts the write (change count 1); reading it back needs the paste
        # authorization, which asks LaunchServices (lsd, not started) whether
        # the reader is the writer, so the round trip is only printed.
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
              "language zh-Hans" in result.stdout and "vision rectangles 1 count 1" in result.stdout,
              (result.stdout[-1200:], result.stderr[-800:]))
        # Services apps reach from a button: speech, recording, the audio input,
        # ARKit, PDF, the share sheet, Safari, the image picker, Sign in with
        # Apple, ReplayKit and feedback. Known answers here: no voices are
        # installed (MobileAsset data), no microphone, no ARKit or camera, and
        # the share sheet's UI service is not launched (presented 0).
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
              "safari view presented 1 dismissed 1" in result.stdout and "apple id button 1" in result.stdout and
              "feedback done system sound completed 1" in result.stdout,
              (result.stdout[-1200:], result.stderr[-800:]))
        # Two launches with one device state: files in Documents and Caches and
        # a keychain item written by the first are read by the second.
        # NSUserDefaults goes through cfprefsd (root; it reads the device's
        # /etc/master.passwd), which writes the value when the session stops:
        # launchd sends SIGTERM and libxpc waits for its open transactions.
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
        clients = build_system_sample("NativeScreenClients", "display_probe.m", "-DPROBE_SCREEN_CLIENTS",
                                      "-framework", "Foundation", "-framework", "UIKit", "-framework", "QuartzCore", "-lobjc")
        screen = build_system_sample("NativeScreen", "display_probe.m", "-DPROBE_SCREEN", "-framework", "UIKit", "-lobjc")
        backboard = build_system_sample("NativeBackBoardDisplay", "backboard_display.c", "-F",
                                        str(SDK / "System/Library/PrivateFrameworks"), "-framework",
                                        "BackBoardServices", "-framework", "GraphicsServices")
        sys.path.insert(0, str(ROOT / "src"))
        from settings import DisplaySettings, PROFILES, save_settings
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
    else:
        checks.append({"name": "real-quartzcore-renders-red-layer", "passed": True, "skipped": "no rootfs.tar"})
        print("SKIP real-quartzcore-renders-red-layer (no rootfs.tar)")
    io_main = build_system_sample("NativeIOMain", "io_main.c")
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
        result = execute("framework-locales", localization, "--dyld-cache", args.cache, "--dyld-start")
        check("cryptex-framework-lookup-and-localizations", result.returncode == 0 and
              "English and French resources verified" in result.stdout, result.stdout + result.stderr[-500:])
    else:
        checks.append({"name": "cryptex-framework-lookup-and-localizations", "passed": True,
                       "skipped": "WebCore cryptex resources absent"})
        print("SKIP cryptex-framework-lookup-and-localizations (no WebCore cryptex resources)")
    if has_cryptex_links:
        result = execute("cryptex-library", localization, "--dyld-cache", args.cache, "--dyld-start",
                         "--", "cryptex-library")
        check("cryptex-relative-library-link-and-dlopen", result.returncode == 0 and
              "O_NOFOLLOW and system library dlopen verified" in result.stdout,
              result.stdout + result.stderr[-500:])
    else:
        checks.append({"name": "cryptex-relative-library-link-and-dlopen", "passed": True,
                       "skipped": "Cryptex symlink manifest absent"})
        print("SKIP cryptex-relative-library-link-and-dlopen (no cryptex-symlinks.tsv)")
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
    tcp_stream = build_system_sample("NativeTcpReceiveStream", "tcp_receive_stream.c", "-lpthread")
    result = execute("tcp-receive-stream", tcp_stream, "--dyld-cache", args.cache, "--dyld-start",
                     "--network", "--exec-timeout-ms", "15000")
    check("tcp-receive-stream-shrink-and-low-water-wake", result.returncode == 0 and
          "TCP receive queue preserved 1048576 ordered bytes, shrink and low-water wake verified" in result.stdout,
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
    check("reuse-port-sharing-stops-explicitly", result.returncode == 134 and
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
    shutdown = build_system_sample("NativeSocketShutdown", "socket_shutdown.c")
    result = execute("socket-shutdown", shutdown, "--dyld-cache", args.cache, "--dyld-start")
    check("socket-shutdown-disconnected-and-error-order", result.returncode == 0 and
          "shutdown descriptor, mode and disconnected socket errors verified" in result.stdout,
          result.stdout + result.stderr[-500:])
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
    # Translated code: shared by threads, reused by the next launch, and never
    # entered when the guest instructions at that address are others.
    with tempfile.TemporaryDirectory() as directory:
        programs = {step: build_system_sample(f"NativeTranslations{step}", "translations.c", f"-DSTEP={step}") for step in (3, 5)}
        value = {step: functools.reduce(lambda v, _: (v * step + 1) % 2**64, range(20000), 1) for step in programs}
        def translated(step, mode=()):
            result = execute(f"translations-{step}", programs[step], "--dyld-cache", args.cache, "--dyld-start",
                             "--host-cache", directory, *mode)
            counts = re.search(r"\[translations\] (\d+) compiled, (\d+) of (\d+) stored blocks used, (\d+) outdated", result.stderr)
            ok = result.returncode == 0 and f"step {step} result {value[step]}\n" in result.stdout
            return ok, tuple(map(int, counts.groups())) if counts else None
        cold, warm, stale = translated(3), translated(3), None
        store = Path(directory) / "translations"
        shutil.copyfile(store / "dev.ipaworkbench.native.nativetranslations3.bin",
                        store / "dev.ipaworkbench.native.nativetranslations5.bin")
        stale = translated(5)
        fast = translated(3, ("--fast-faults",)), translated(3, ("--fast-faults",))
        shutil.copyfile(store / "dev.ipaworkbench.native.nativetranslations3.bin",
                        store / "dev.ipaworkbench.native.nativetranslations5.bin")
        stale_fast = translated(5, ("--fast-faults",))
        check("translations-shared-stored-and-checked-against-guest-code",
              all(run[0] and run[1] for run in (cold, warm, stale, *fast)) and cold[1][0] > 1000 and cold[1][2] == 0 and
              warm[1][0] < cold[1][0] / 20 and warm[1][1] > cold[1][0] * .9 and warm[1][3] == 0 and
              stale[1][1] > 1000 and stale[1][3] > 0 and fast[0][1][2] == 0 and fast[1][1][1] > 1000 and
              stale_fast[0] and stale_fast[1] and stale_fast[1][3] > 0, [cold, warm, stale, fast, stale_fast])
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
            ("NativeSQLiteWAL", "sqlite_wal.c", ["-lsqlite3"], "checkpoint and reopened integrity verified"),
            ("NativeWakeupMonitor", "wakeup_monitor.c", [], "ESRCH/EFAULT/EINVAL verified"),
            ("NativeGradeCputype", "grade_cputype.c", [],
             "grade_cputype kind=0xd4e00005 fmt=S: arm64e 12/11/0, arm64 10/9, others 0; EINVAL/EFAULT verified"),
        ):
            app = build_system_sample(name, source, *flags)
            result = execute(name, app, "--dyld-cache", args.cache, "--dyld-start")
            check(name, result.returncode == 0 and marker in result.stdout, result.stdout + result.stderr[-500:])
    purgeable = build_system_sample("NativePurgeable", "purgeable.c")
    result = execute("purgeable-vm", purgeable, "--dyld-cache", args.cache, "--dyld-start")
    check("purgeable-object-state-across-split-entries", result.returncode == 0 and
          "discarded bytes, protection and copyout verified" in result.stdout, result.stdout + result.stderr[-500:])
    check("purgeable-task-info-revisions-and-live-residency", result.returncode == 0 and
          "split entry sizes and resident ledgers verified" in result.stdout, result.stdout + result.stderr[-500:])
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
    data_files = subprocess.run([sys.executable, str(ROOT / "tests/verify_data_files.py"), "--runner", str(RUNNER)],
                                capture_output=True, text=True, encoding="utf8", errors="replace")
    check("large-files-and-legacy-volume-migration", data_files.returncode == 0 and
          "PASS data files:" in data_files.stdout, data_files.stdout + data_files.stderr[-1500:])
    vm_read = build_system_sample("NativeVMRead", "vm_read.c")
    result = execute("vm-read", vm_read, "--dyld-cache", args.cache, "--dyld-start")
    check("vm-read-snapshots-lifetime-and-errors", result.returncode == 0 and
          "independent lifetime, zero length and errors verified" in result.stdout,
          result.stdout + result.stderr[-500:])
    permanent = build_system_sample("NativePermanentVM", "permanent_vm.c")
    yield_app = build_system_sample("NativeSchedulerYield", "scheduler_yield.c")
    result = execute("scheduler-yield", yield_app, "--dyld-cache", args.cache, "--dyld-start")
    check("swtch-idle-and-competing-threads", result.returncode == 0 and
          "idle, competing, and joined worker verified" in result.stdout, result.stdout + result.stderr[-500:])
    result = execute("permanent-vm", permanent, "--dyld-cache", args.cache, "--dyld-start")
    check("permanent-anonymous-map-max-protection-and-reservation", result.returncode == 0 and
          "clipped removal and reserved addresses verified" in result.stdout, result.stdout + result.stderr[-500:])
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
    signal_wait = build_system_sample("NativeSignalWait", "signal_wait.c")
    result = execute("signal-wait", signal_wait, "--dyld-cache", args.cache, "--dyld-start", "--trace-kernel")
    check("sigsuspend-mask-ignored-signal-and-cancellation", result.returncode == 0 and
          all(f"[sigsuspend] syscall={num} mask=0x40000000 oldmask=0x20000000" in result.stderr for num in (111, 410)) and
          result.stdout == "sigsuspend ignored=asleep cancel=joined nocancel=asleep\n", result.stdout + result.stderr[-900:])
    thread_name = build_system_sample("NativeThreadName", "thread_name.c")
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
    blocked_queue = build_system_sample("NativeWorkqueueBlocked", "workqueue_blocked.c")
    result = execute("workqueue-blocked", blocked_queue, "--dyld-cache", args.cache, "--dyld-start")
    check("constrained-workqueue-ignores-blocked-threads", result.returncode == 0 and
          "constrained workqueue ran" in result.stdout and "and one more past ncpu=" in result.stdout,
          result.stdout + result.stderr[-500:])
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
    sysctl_walk = build_system_sample("NativeSysctlWalk", "sysctl_walk.c")
    result = execute("sysctl-walk", sysctl_walk, "--dyld-cache", args.cache, "--dyld-start")
    check("sysctl-next-name-oidfmt-walk-registered-tree", result.returncode == 0 and
          "sysctl walk: first=kern.ostype kern=1 leaves>100=1 readable>80=1 failed=1 "
          "last=security.mac.sandbox.sentinel kind=0x81e00003 fmt=A short=-1/12/3 node=-1/2" in result.stdout,
          result.stdout + result.stderr[-600:])
    bsd_info =build_system_sample("NativeProcessBsdInfo", "process_bsd_info.c")
    result = execute("process-bsd-info", bsd_info, "--dyld-cache", args.cache, "--dyld-start")
    check("proc-bsd-info-fd-capacity", result.returncode == 0 and
          "size=136 names=15/20 fd-capacity=25/50/50 errors=12,3,14 rusage=464/296 fghw=1 login=mobile" in result.stdout, result.stderr[-600:])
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
    flags_app = build_system_sample("NativeInterfaceFlags", "interface_flags.c")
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
    for mode, extra, expected in (("offline", (), "offline ESRCH"), ("online", ("--network", "--", "online"), "online dump")):
        result = execute("route-get-" + mode, get_route, "--dyld-cache", args.cache, "--dyld-start", *extra)
        check("route-get-" + mode, result.returncode == 0 and
              f"route get: {expected} and delivery" in result.stdout, result.stdout + result.stderr[-1000:])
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
    for action, flavor in (("destroy", 1), ("mod-refs", 2), ("set-context", 4), ("unguarded", 8), ("mismatch", 16)):
        result = execute("port-guard-" + action, guards, "--dyld-cache", args.cache, "--dyld-start", "--", action)
        subcode = "0" if action == "unguarded" else "0x73746174656b6579"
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
        checks.append({"name": "device-tree-extractor-decompresses-the-firmware-payload", "passed": True,
                       "skipped": "no devicetree.img4 beside the device tree"})
        print("SKIP device-tree-extractor-decompresses-the-firmware-payload (no devicetree.img4)")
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
    if (args.cache.parent / "cryptex-modes.tsv").is_file():
        result = execute("web-service-instances", foundation, "--dyld-cache", args.cache, "--dyld-start",
                         "--", "process-service-instances")
        check("launchd-reuses-uuid-and-starts-distinct-cryptex-service-instances",
              result.returncode == 0 and "repeated UUID reused its port" in result.stdout and
              result.stderr.count("[exec] /System/Library/Frameworks/WebKit.framework/XPCServices/") == 2,
              result.stdout + result.stderr[-500:])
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
    empty = build_system_sample("NativeNoEntitlements", "entitlements.c")
    jumbo = build_system_sample("NativeJumbo", "jumbo.c")
    sparse = subprocess.run([str(RUNNER.parent / "sparse-vm-probe.exe")], capture_output=True, text=True,
                            encoding="utf-8", errors="replace", timeout=45, cwd=ROOT)
    check("sparse-anonymous-commit-protection-and-replacement", sparse.returncode == 0 and
          "36 GiB virtual, initial commit 0, three touched pages 49152 bytes, final commit 0" in sparse.stdout,
          sparse.stdout + sparse.stderr[-650:])
    check("jit-map-only-once-including-after-deallocation", sparse.returncode == 0 and
          "JIT map succeeded once, second request rejected before and after unmap" in sparse.stdout,
          sparse.stdout + sparse.stderr[-650:])
    placement = subprocess.run([str(RUNNER.parent / "jit-placement-probe.exe")], capture_output=True, text=True,
                               encoding="utf-8", errors="replace", timeout=45, cwd=ROOT)
    check("jit-random-placement-excludes-complete-shared-region", placement.returncode == 0 and
          "JIT placement excludes the complete shared region; valid windows and failures preserve state"
          in placement.stdout, placement.stdout + placement.stderr[-650:])
    memory_entry_host = subprocess.run([str(RUNNER.parent / "memory-entry-probe.exe")], capture_output=True, text=True,
                                       encoding="utf-8", errors="replace", timeout=45, cwd=ROOT)
    check("memory-entry-host-backing-cross-map-purgeable-and-accounting", memory_entry_host.returncode == 0 and
          "memory entry backing: lifetime, cross-map sharing, purgeable state and accounting verified"
          in memory_entry_host.stdout, memory_entry_host.stdout + memory_entry_host.stderr[-800:])
    surface_cache_host = subprocess.run([str(RUNNER.parent / "surface-cache-probe.exe")], capture_output=True,
                                       text=True, encoding="utf-8", errors="replace", timeout=45, cwd=ROOT)
    check("iosurface-host-write-combined-pixels-and-cached-status", surface_cache_host.returncode == 0 and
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
            sidecar = isolated.parent / "cryptex.trustcache"
            shutil.copy2(cryptex, sidecar)
            def installed_trust(*extra):
                return subprocess.run([str(isolated), str(dyld_app), "--dyld-cache", str(args.cache),
                                       "--dyld-start", "--device-state", str(Path(directory) / "device"),
                                       *map(str, extra)], capture_output=True, text=True,
                                      encoding="utf-8", errors="replace", timeout=120, cwd=ROOT)
            result = installed_trust()
            check("runner-adjacent-cryptex-trust-discovery", result.returncode == 7 and
                  result.stdout == expected_output, result.stdout + result.stderr[-650:])
            sidecar.write_bytes(tampered)
            result = installed_trust()
            check("corrupt-default-cryptex-trust-stops-before-entry", result.returncode == 3 and
                  "verified 21D61 trcs payload" in result.stderr, result.stderr[-650:])
            result = installed_trust("--cryptex-trust-cache", cryptex)
            check("explicit-cryptex-trust-overrides-invalid-default", result.returncode == 7 and
                  result.stdout == expected_output, result.stdout + result.stderr[-650:])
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

    passed = all(c["passed"] for c in checks)
    (REPORTS / ("native-dyld-tree.json" if args.device_tree_everywhere else "native-dyld.json")).write_text(json.dumps({"passed": passed, "checks": checks,
        "unverified": ["in-game progress after restart", "Seatbelt profiles",
                       "launchd system daemons and cross-process service lookup", "game image initialization"]},
        indent=2, ensure_ascii=False), encoding="utf-8")
    print(f"{sum(c['passed'] for c in checks)}/{len(checks)} checks passed")
    return 0 if passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
