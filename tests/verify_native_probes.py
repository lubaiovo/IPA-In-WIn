"""Independent correctness probes. Never gate on their benchmark measurements."""
from functools import wraps
from pathlib import Path
import os
import re
import subprocess
import tempfile

from build_native_dyld_sample import build_system_sample, entitle
from build_native_samples import ROOT, SDK


def host_probes(check, execute, surface):
    # Companion binaries share the surface probe's stage. Keep the driver's
    # temporary pipeline library out of the build and away from other runs.
    match = re.fullmatch(r"d3d12-surface-probe(-s\d+[a-z]?)?", surface.stem)
    suffix = match[1] if match and match[1] else ""
    for name, options, marker in (
        ("wait-groups", (), "WaitSet group coalescing: 8 cases, no extra notification"),
        ("d3d12-audit", (), "PASS removed residency fence rejected"),
        ("d3d12-lock", ("--verify",), "upload, release before completion and readback passed"),
        ("d3d12-pipeline", (), "PASS"),
    ):
        exe = surface.resolve().with_name(f"{name}-probe{suffix}.exe")
        try:
            with tempfile.TemporaryDirectory(dir=ROOT / ".build", ignore_cleanup_errors=True) as work:
                result = subprocess.run([exe, *options], cwd=work, capture_output=True, text=True,
                                        encoding="utf8", errors="replace", timeout=30 if name == "translator" else 90)
            ok = result.returncode == 0 and marker in result.stdout.splitlines()
            check(name, ok, result.stdout + result.stderr)
        except (OSError, subprocess.TimeoutExpired) as error:
            check(name, False, str(error))


def translator_oracle(check, execute, runner):
    from verify_translator_oracle import build_program, program, verify
    # Include translator_interrupts.s and all directed cases in each mode.
    with tempfile.TemporaryDirectory(dir=ROOT / ".build", ignore_cleanup_errors=True) as work:
        functions, assembly = program(1, 1, 32)
        app = build_program(Path(work), assembly, len(functions))
        verify(app, runner, functions, 1, len(functions), 2)
    check("translator-unicorn-interrupts-and-fault-retries", True, f"seed 1, {len(functions)} functions")


def add_probes(suite, args, shim, scene, uikit):
    boot = ("--dyld-cache", args.cache, "--dyld-start", "--exec-timeout-ms", "60000")
    system = (*boot, "--shim", shim, "--hidden-window")

    def probe(function):
        # Reuse translations within a group. A second group or invocation
        # must never update the same service cache while the first runs.
        @suite.parallel
        @wraps(function)
        def isolated(check, execute):
            with tempfile.TemporaryDirectory(dir=ROOT / ".build", ignore_cleanup_errors=True) as cache:
                def run(name, app, *params, **options):
                    return execute(name, app, "--host-cache", cache, *params, **options)
                function(check, run)
        return isolated

    @probe
    def thread_slots(check, execute):
        app = build_system_sample("NativeManyThreads", "many_threads.c", "-mcpu=apple-a12")
        result = execute("many-threads", app, *boot)
        check("many-threads", result.returncode == 0 and "many threads OK" in result.stdout,
              result.stdout + result.stderr[-600:])
        # New code that eight threads reach at once, then the same from the stored translations.
        app = build_system_sample("NativeColdThreads", "cold_threads.c", "-O2")
        for name in ("cold-threads", "cold-threads-stored"):
            result = execute(name, app, *boot)
            check(name, result.returncode == 0 and "cold threads OK b828c8eadfe1be22" in result.stdout,
                  result.stdout[-600:] + result.stderr[-600:])

    @probe
    def waits_and_usage(check, execute):
        # Threads of low priority that main waits for get its priority, and give all of it back.
        app = build_system_sample("NativePriorityLoans", "priority_loans.c", "-O2")
        result = execute("priority-loans", app, *boot, env={**os.environ, "IPA_CHECK_LOANS": "1"})
        loans = re.search(r"\[loans\] pid=\d+ made=(\d+) lent=(-?\d+)", result.stderr)
        check("priority-loans", result.returncode == 0 and result.stdout.splitlines() == [
            "mutex 600", "queue 400", "requests 160, without an answer 40", "priority loans OK"] and
            loans is not None and int(loans[1]) >= 200 and loans[2] == "0", result.stdout[-600:] + result.stderr[-600:])
        # The running sums of the memory map, compared with a walk through all of it for each question.
        app = build_system_sample("NativeVmChurn", "vm_churn.c", "-O2")
        result = execute("memory-sums", app, *boot, env={**os.environ, "IPA_CHECK_USAGE": "1"})
        check("memory-sums", result.returncode == 0 and "TASK_VM_INFO" in result.stdout and "[memory]" not in result.stderr,
              result.stdout[-600:] + result.stderr[-600:])
        # A large mlock: other threads map memory meanwhile, wire the same pages and take a part away.
        app = build_system_sample("NativeWireLarge", "wire_large.c", "-O2")
        result = execute("wire-large", app, *boot, env={**os.environ, "IPA_CHECK_USAGE": "1"})
        check("wire-large", result.returncode == 0 and result.stdout.endswith("large wire OK\n") and
              "[memory]" not in result.stderr, result.stdout[-600:] + result.stderr[-600:])
        # Large mappings of a file of the bundle: shared, private, from an offset, wired, named, read by four threads.
        app = build_system_sample("NativeLargeFileMap", "large_file_map.c", "-O2")
        blob, size = app / "blob.bin", (6 << 20) + 5000
        if not blob.exists() or blob.stat().st_size != size:
            blob.write_bytes(bytes(((i >> 14) * 31 + (i >> 7) * 5 + i * 7) & 255 for i in range(size)))
        result = execute("large-file-map", app, *boot, env={**os.environ, "IPA_CHECK_USAGE": "1"})
        check("large-file-map", result.returncode == 0 and result.stdout.endswith("large file maps OK\n") and
              "[memory]" not in result.stderr, result.stdout[-600:] + result.stderr[-600:])

    @probe
    def kernel_interfaces(check, execute):
        iokit = SDK / "System/Library/Frameworks/IOKit.framework/Versions/A/IOKit.tbd"
        app = build_system_sample("NativeSurfacePortMig", "surface_port_mig.c", "-framework", "CoreFoundation",
                                  "-framework", "IOSurface", str(iokit))
        result = execute("surface-port-mig", app, *boot)
        check("surface-port-mig", result.returncode == 0 and "mapping lifetime verified; PASS exit=0" in result.stdout,
              result.stdout[-600:] + result.stderr[-600:])
        headers = ROOT / ".build/references/xnu-xnu-10002.81.5/bsd"
        if not (headers / "sys/proc_info.h").is_file():
            check.skip("socketinfo-layout", "no XNU 10002.81.5 reference headers")
            return
        app = build_system_sample("NativeSocketInfoLayout", "proc_fd_socketinfo_layout.c", "-I" + str(headers))
        result = execute("socketinfo-layout", app, *boot)
        check("socketinfo-layout", result.returncode == 0 and result.stdout.splitlines() == [
            "proc_fileinfo=24/8 socket_info=768/8 socket_fdinfo=792/8 flavor=792",
            "offsets soi_so=136 soi_pcb=144 soi_rcv=184 soi_snd=208 soi_proto=240"],
            result.stdout + result.stderr[-600:])

    @probe
    def socket_edges(check, execute):
        # Loopback works even with external networking disabled.
        for source, expected in (
            ("local_note_limits.c", "local peer write space and read high water verified"),
            ("socket_except.c", "distinct socket READ and EXCEPT low water, clear and EOF verified"),
            ("socket_drain.c", "blocked recv and accept drained, replacement socket usable"),
            ("tcp_peek_error.c", "connect refusal, peek and one-shot SO_ERROR verified"),
            ("tcp_shutdown_edges.c", "TCP local EOF, repeated and partial shutdown verified"),
            ("udp_message_bounds.c", "UDP control bounds, peek flags and short source address verified"),
            ("necp_errors.c", "NECP client and session errors verified"),
            ("extract_right.c", "extract right OK"),
        ):
            name = Path(source).stem
            app = build_system_sample("Native" + name.title().replace("_", ""), source)
            result = execute(name, app, *boot)
            check(name, result.returncode == 0 and expected in result.stdout, result.stdout + result.stderr[-600:])

    @probe
    def jit_ordering(check, execute):
        order = build_system_sample("NativeAtomicOrder", "atomic_order.c", "-mcpu=apple-a12")
        straight = build_system_sample("NativeJitStraight", "jit_straight.s")
        for mode, flags in (("precise", ()), ("fast", ("--fast-faults",))):
            name = "atomic-order-" + mode
            result = execute(name, order, *boot, *flags)
            check(name, result.returncode == 0 and "PASS atomic order:" in result.stdout,
                  result.stdout + result.stderr[-600:])
            name = "jit-straight-" + mode
            result = execute(name, straight, "--mute-audio", "--no-init", *flags, "--call", "straight")
            check(name, result.returncode == 0 and "_straight -> 32768 (0x8000)" in result.stdout,
                  result.stdout + result.stderr[-600:])

    @probe
    def mapping_lifetime(check, execute):
        address = build_system_sample("NativeAddressSpace", "address_space.c")
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as work:
            result = execute("address-space", address, *boot, "--device-state", Path(work) / "device")
        check("address-space-gaps-and-shared-aliases", result.returncode == 0 and "address space OK" in result.stdout,
              result.stdout + result.stderr[-600:])
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as work:
            app = build_system_sample("NativeJumboMapping", "jumbo_mapping.c", output_dir=Path(work))
            result = execute("jumbo-ordinary", app, *boot, "--", "ordinary")
            check("jumbo-ordinary", result.returncode == 0 and "36 GiB mmap errno=12" in result.stdout,
                  result.stdout + result.stderr[-600:])
            entitle(app, "dev.ipaworkbench.native.nativejumbomapping",
                    {"com.apple.developer.kernel.extended-virtual-addressing": True})
            result = execute("jumbo-sparse", app, *boot)
            check("jumbo-sparse", result.returncode == 0 and "interior protections changed, unmapped" in result.stdout,
                  result.stdout + result.stderr[-600:])

    @probe
    def resource_lifetime(check, execute):
        # A bounded pass exercises the sample's assertions. Long-term host
        # memory and handle measurements belong to resource_soak.py.
        app = build_system_sample("NativeSoak", "resource_soak.c")
        for mode in ("thread", "ipc", "tcp", "map", "log", "jit"):
            name = "resource-soak-" + mode
            result = execute(name, app, *boot, "--", mode, "128")
            ok = result.returncode == 0 and f"soak {mode} 128 us=" in result.stdout
            if mode == "log":
                ok &= result.stdout.startswith("".join(chr(97 + i % 26) * 1023 + "\n" for i in range(128)))
            check(name, ok, result.stdout[-300:] + result.stderr[-600:])

    @probe
    def device_queries(check, execute):
        app = build_system_sample("NativePairedRegistry", "paired_registry.m", "-framework", "Foundation", "-fobjc-arc")
        result = execute("paired-registry", app, *system)
        check("paired-registry", result.returncode == 0 and
              result.stdout.splitlines() == ["registry ready", "registry read 0 count 0", "registry read 1 count 0"],
              result.stdout + result.stderr[-600:])
        app = build_system_sample("NativeSystemAnswer", "system_answer.c", "-framework", "CoreFoundation", "-lMobileGestalt")
        result = execute("system-answer", app, *system, "--", "ProductType")
        check("gestalt-product-type", result.returncode == 0 and "MobileGestalt service reply received" in result.stdout
              and "iPhone16,2" in result.stderr.splitlines(), result.stdout + result.stderr[-600:])

    @probe
    def capture_sessions(check, execute):
        for source, expected in (("capture_once.m", r"FigCaptureSessionRemoteCreate: err=0 pointer=0x[1-9a-fA-F][\da-fA-F]*"),
                                 ("capture_preview.m", r"session 1 running 0 inputs 0\npreview 1 attached 1 connection 0")):
            name = Path(source).stem
            app = build_system_sample("Native" + name.title().replace("_", ""), source, *uikit,
                                      "-framework", "CoreFoundation", "-framework", "AVFoundation")
            result = execute(name, app, *system)
            check(name, result.returncode == 0 and re.search(expected, result.stdout), result.stdout + result.stderr[-600:])

    @probe
    def photo_permissions(check, execute):
        for source, access, frameworks in (
            ("photo_library.m", "allow", ()),
            ("privacy.m", "deny", ("AVFoundation", "Contacts", "AppTrackingTransparency", "EventKit",
                                   "Speech", "MediaPlayer")),
        ):
            name = Path(source).stem
            bundle = "Native" + name.title().replace("_", "")
            identifier = "dev.ipaworkbench.native." + bundle.lower()
            extra = [flag for framework in frameworks for flag in ("-framework", framework)]
            app = entitle(build_system_sample(bundle, source, *uikit, "-framework", "CoreFoundation",
                                              "-framework", "Photos", *extra), identifier)
            with tempfile.TemporaryDirectory(dir=ROOT / ".build", ignore_cleanup_errors=True) as work:
                photos = Path(work) / "photos"
                photos.mkdir()
                # Only synthetic images. Decline deletion and any other prompts.
                result = execute(name, scene, "--client-app", app, *system, "--launchd-service",
                                 "com.apple.frontboard.systemappservices", "--device-state", Path(work) / "device",
                                 "--photos", photos, "--photo-access", access, "--alert-answers", "1111111111",
                                 "--", identifier)
            if name == "photo_library":
                markers = ("status 3", "assets 0", "save 1 (null)", "saved asset 640x480 type 1",
                           "thumbnail {267, 200} (null)", "full size {640, 480} (null)",
                           "UIImageWriteToSavedPhotosAlbum (null)", "change: 1 inserted, 2 in all",
                           "file and album 1 (null)", "album An album has 1", "delete 0 PHPhotosErrorDomain 3072",
                           "left 3", "photo library done")
                lines = re.sub(r"^[\d.]+ ", "", result.stdout, flags=re.M).splitlines()
                ok = all(marker in lines for marker in markers) and re.search(
                    r"^data [1-9]\d* public\.jpeg 1 \(null\)$", "\n".join(lines), re.M)
            else:
                # Check each callback and its state, independently of the diagnostic ", late" suffix.
                expected = {"photos": (2, 2), "add photos": (2, 2), "camera": (2, 0), "microphone": (2, 0),
                            "contacts": (2, 0), "calendar": (0, 0), "reminders": (0, 0),
                            "tracking": (1, 1), "music": (1, 1), "speech": (1, 1)}
                ok = [line.removesuffix(", late") for line in result.stdout.splitlines()] == [
                    f"{key}: {state}, asked {reply}, then {state}" for key, (state, reply) in expected.items()
                ] + ["privacy done"]
            check(name, result.returncode == 0 and ok, result.stdout + result.stderr[-600:])

    @probe
    def layer_contents(check, execute):
        soak = build_system_sample("NativeSoakUI", "resource_soak_ui.m", *uikit)
        result = execute("resource-soak-ui", soak, *system, "--", "smoke")
        check("resource-soak-ui", result.returncode == 0 and "soak ui 200 us=" in result.stdout,
              result.stdout + result.stderr[-600:])
        app = build_system_sample("NativeCaRenderer", "ca_renderer.m", *uikit, "-framework", "CoreFoundation")
        result = execute("ca-renderer", app, *system)
        labels = ["solid", "image", "scaled image", "rounded", "group opacity",
                  "gradient", "shadow", "shape", "mask", "rotated"]
        check("ca-renderer", result.returncode == 0 and "layer renderer verified" in result.stdout.splitlines()
              and re.findall(r"^(.+): above2=", result.stdout, re.M) == labels, result.stdout + result.stderr[-600:])
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as work:
            app = build_system_sample("NativeSystemQueryUi", "system_query_ui.m", *uikit, "-framework", "CoreFoundation",
                                      "-lMobileGestalt", output_dir=Path(work))
            (app / "query.txt").write_text("ProductType", encoding="utf8")
            result = execute("system-query-ui", scene, "--client-app", app, *system, "--launchd-service",
                             "com.apple.frontboard.systemappservices", "--device-state", Path(work) / "state",
                             "--", "dev.ipaworkbench.native.nativesystemqueryui")
            check("gestalt-main-queue-and-system-image", result.returncode == 0 and
                  "UIKit main-queue query returned" in result.stdout and "iPhone16,2" in result.stderr.splitlines()
                  and re.search(r"UIKit system image returned: [1-9]\d*x[1-9]\d*", result.stdout),
                  result.stdout + result.stderr[-600:])

    @suite.parallel
    def preferences(check, execute):
        app = build_system_sample("NativePreferences", "preferences.m", "-framework", "Foundation", "-lobjc", "-fobjc-arc")
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as work:
            result = execute("preferences", app, *system, "--device-state", Path(work) / "alone")
            check("preferences", result.returncode == 0 and "checked" in result.stdout.splitlines(),
                  result.stdout + result.stderr[-600:])
            for mode, flags, marker in (("write", (), "checked"), ("read", ("--diag-env", "PREFS_READ=1"), "reopened")):
                name = "preferences-" + mode
                result = execute(name, scene, "--client-app", app, *system, "--device-state", Path(work) / "device",
                                 "--launchd-service", "com.apple.frontboard.systemappservices", *flags, "--",
                                 "dev.ipaworkbench.native.nativepreferences")
                check(name, result.returncode == 0 and marker in result.stdout.splitlines(),
                      result.stdout + result.stderr[-600:])
            # The two sample processes share the same launchd and preferences daemons.
            result = execute("preferences-notify", app, "--client-app", app, *system, "--device-state", Path(work) / "pair",
                             "--diag-env", "PREFS_OBSERVE=1", "--", "writer")
            check("preferences-notify", result.returncode == 0 and {"checked", "notified"} <= set(result.stdout.splitlines()),
                  result.stdout + result.stderr[-600:])

    if args.include_pending:
        @probe
        def pending_samples(check, execute):
            for name, source, flags, marker in (
                ("NativeMachReceiveLifetime", "mach_receive_lifetime.c", (), "moved back: events=1"),
                ("NativeFileRace", "file_race.c", (), "64 rounds verified:"),
            ):
                app = build_system_sample(name, source, *flags)
                result = execute(name, app, *(system if source.endswith(".m") else boot))
                check(name, result.returncode == 0 and marker in result.stdout, result.stdout + result.stderr[-600:])
