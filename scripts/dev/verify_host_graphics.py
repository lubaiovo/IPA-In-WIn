"""Re-run the project-owned Windows D3D12 probe, checkpointing each result."""
from __future__ import annotations

import argparse
import csv
from datetime import datetime, timezone
import hashlib
import io
import json
import os
from pathlib import Path
import subprocess
from time import perf_counter
from uuid import uuid4

ROOT = Path(__file__).resolve().parents[2]
HIDDEN = getattr(subprocess, "CREATE_NO_WINDOW", 0) | getattr(subprocess, "IDLE_PRIORITY_CLASS", 0)
CHECKS = (
    ("base-graphics", (), "D3D12 overlay edges: 16 frames"),
    ("resize-shrink", ("--verify-snapshot-shrink",), "D3D12 snapshot after source shrink"),
    ("resize-grow", ("--verify-snapshot-grow",), "D3D12 snapshot after buffer growth"),
    ("transfers", ("--verify-transfer-lifecycle",), "D3D12 staging lifecycle"),
    ("layer-acceptance", ("--verify-overlay-accept",), "D3D12 overlay acceptance: 25 frames"),
    ("layer-snapshots", ("--verify-snapshots",), "D3D12 snapshots: 21 frames"),
    ("transparent-layer", ("--verify-transparent-overlay",), "D3D12 transparent overlay: 8 frames"),
    ("sparse-layer", ("--verify-sparse-overlay-copies",), "D3D12 sparse overlay copies: 9 scaled frames"),
    ("composition-variants", ("--verify-overlay-variants",), "D3D12 overlay variants: 5 frames"),
    ("cross-format-layer", ("--verify-overlay-shader-cache",), "D3D12 overlay shader cache: 16 frames"),
)
SOFTWARE_GROWTH = (
    "software-growth", ("--verify-software-present-growth-large",),
    "D3D12 uncaptured software present: snapshots, staging, resize and capture verified",
)
CANDIDATE_GRAPHICS = (
    ("wide-capture", ("--verify-wide-capture",), "D3D12 wide capture: FP16 and RGB10 raw rows and SDR previews verified"),
    ("native-color", ("--verify-native-color-sampling",), "D3D12 native RGB samples: FP16 and RGB10 change, alpha and ROI verified"),
    ("compact-sampling", ("--verify-compact-sampling",), "D3D12 compact sampling: RGBA8, RGB10, FP16 pixels and promotion verified"),
    ("capacity-reuse", ("--verify-bounded-capacity",), "D3D12 capacity reuse: nearby extents retained; oversized combination rejected"),
    ("offscreen-overlay", ("--verify-offscreen-overlay",), "D3D12 offscreen overlay: four edges, partial pixels and hidden revisions verified"),
    ("backdrop-resize", ("--verify-backdrop-resize",), "D3D12 backdrop resize: 11 pixel frames, logical regrowth, height-only, same-list lifetime and spatial cache verified"),
    ("ordinary-views", ("--verify-ordinary-overlay-views",), "D3D12 ordinary views: stable, changed, masked, hidden and new heap pixels verified"),
    ("upload-mapping", ("--verify-overlay-upload-mapping",), "D3D12 overlay upload mapping: dirty regions, pitches and lifetime verified"),
    ("snapshot-source-runs", ("--verify-snapshot-source-runs",), "D3D12 snapshot source runs: ordered independent frozen pixels verified"),
    ("srgb-snapshot", ("--verify-srgb-snapshot-encoding",), "D3D12 snapshot encoding: RGBA and BGRA linear-code and sRGB-code byte views verified"),
    ("metal-mipmap-content", ("--verify-metal-mipmap-matrix",), "Metal mipmap matrix: 8 cases and 41 subresources verified"),
    ("metal-mipmap-order", ("--verify-metal-mipmap-ordering",), "Metal mipmap ordering: 8 submissions and 16 independent results verified"),
    ("metal-release", ("--verify-metal-release-after-upload",), "Metal release after upload: 90 frames, at most 0 released objects kept"),
    ("metal-release-threads", ("--verify-metal-release-threads",), "Metal release with threads: nothing freed before the GPU was done with it"),
    ("metal-array-mipmap-content", ("--verify-metal-array-mipmaps",), "Metal array mipmap matrix: 4 cases and 100 subresources verified"),
    ("metal-array-mipmap-policy", ("--verify-metal-array-mipmap-policy",), "Metal array policy: 5 cases, 23 last-mip captures and 1 preserved parent verified"),
    ("metal-volume-mipmap-content", ("--verify-metal-volume-mipmaps",), "Metal volume mipmaps: 5 cases and 19 subresources verified"),
    ("metal-volume-mipmap-order", ("--verify-metal-volume-mip-ordering",), "Metal volume mip ordering: 6 mixed lists, 18 colors and 6 padded transfers verified"),
    ("metal-1d-uav", ("--verify-metal-1d-uav",), "Metal 1D UAV: 56 words verified across standalone, parent and slice view"),
    ("metal-fp16-resolve", ("--verify-metal-fp16-resolve",), "Metal FP16 resolve: 3 format pairs, 48 resolved texels and 672 canaries verified"),
    ("metal-depth-to-shared", ("--verify-metal-depth-to-shared",), "Metal depth-plane blit: 131 floats, parent, queued view and wide padded rows verified"),
    ("metal-depth-to-private", ("--verify-metal-depth-to-private",), "Metal private depth blit: 115 floats and GPU-ordered padding verified"),
    ("metal-stencil-to-shared", ("--verify-metal-stencil-to-shared",), "Metal stencil-plane blit: 1542 bytes, two selectors and padded shared rows verified"),
    ("metal-stencil-to-private", ("--verify-metal-stencil-to-private",), "Metal private stencil blit: 870 bytes and GPU-ordered padding verified"),
    ("metal-volume-padded-blits", ("--verify-metal-volume-padded-blits",), "Metal volume blits: packed and two aligned padded layouts, bidirectional GPU routing and exact bytes verified"),
    ("metal-present-coordinator", ("--verify-metal-present-coordinator",), "Metal present coordinator: 5 offscreen frames, pending tickets, retained capture and restore verified"),
)


# This mode uses only the probe's own non-activating window. Keep it out of
# the regular offscreen matrix, including on desktop Windows.
HIDDEN_HWND_CHECKS = (
    ("hidden-hwnd-software-resize", ("--verify-hidden-hwnd-software-resize",),
     "Owned hidden HWND software resize: 5 frames, retained pixels, dimensions and retirement verified; visible=0"),
    ("hidden-hwnd-metal-snapshots", ("--verify-hidden-hwnd-metal-snapshots",),
     "Owned hidden HWND Metal snapshots: 3 GPU frames, two queues and frozen pixels verified; visible=0"),
    ("hidden-metal-coordinator", ("--verify-hidden-metal-coordinator",),
     "Owned hidden Metal coordinator: 4 frames, stable attached swap chain, restore and capture verified; visible=0"),
)
HIDDEN_HWND_EVIDENCE = {
    "hidden-hwnd-software-resize": (
        "[hidden-surface]",
        ("[hidden-surface] before-first empty=1",
         "[hidden-surface] first width=37 height=19",
         "[hidden-surface] after-logical-shrink-before-next width=37 height=19",
         "[hidden-surface] after-shrink width=17 height=11",
         "[hidden-surface] after-capacity-grow-before-next empty=1",
         "[hidden-surface] after-grow width=43 height=21"),
        ("[capture] surface has no retained presentation",) * 2,
    ),
    "hidden-hwnd-metal-snapshots": (
        "[hidden-metal]",
        ("[hidden-metal] frozen-red mode=capture visible=0",
         "[hidden-metal] second-queue-green mode=deferred visible=0",
         "[hidden-metal] frozen-red-again mode=deferred visible=0"),
        (),
    ),
    "hidden-metal-coordinator": (
        "[metal-hidden-coordinator]",
        ("[metal-hidden-coordinator] red-first 64x48 mode=capture pixels=3072",
         "[metal-hidden-coordinator] green-second-queue 32x24 mode=deferred pixels=768",
         "[metal-hidden-coordinator] restore-plus-overlay 64x48 mode=deferred pixels=3072",
         "[metal-hidden-coordinator] restore-without-overlay 32x24 mode=capture pixels=768"),
        (),
    ),
}


def utc():
    return datetime.now(timezone.utc).isoformat(timespec="seconds")


def file_sha256(path):
    with path.open("rb") as fp:
        return hashlib.file_digest(fp, "sha256").hexdigest()


def project_paths(root, probe, out=None, *, probe_prefix="d3d12-surface-probe", report_prefix="host-graphics"):
    build = (root / ".build").resolve(strict=True)
    reports = (build / "reports").resolve(strict=True)
    if not build.is_relative_to(root) or not reports.is_relative_to(build):
        raise ValueError("build and reports must stay within this project")
    binary = (root / probe).resolve(strict=True)
    if (not binary.is_relative_to(build) or not binary.is_file()
            or not binary.name.casefold().startswith(probe_prefix.casefold())
            or binary.suffix.casefold() != ".exe"):
        raise ValueError(f"expected a project-built {probe_prefix} EXE under .build")
    if out is None:
        now = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ")
        out = reports / f"{report_prefix}-{now}-{uuid4().hex[:8]}"
    else:
        out = (root / out).resolve()
    if out == reports or not out.is_relative_to(reports) or not out.parent.is_dir():
        raise ValueError("output must be a new directory within .build/reports, with an existing parent")
    return binary, out


def checkpoint(path, result):
    new = path.with_name(f".{path.name}.{uuid4().hex}.tmp")
    created = False
    try:
        with new.open("x", encoding="utf-8", newline="\n") as fp:
            created = True
            json.dump(result, fp, indent=2)
            fp.write("\n")
            fp.flush()
            os.fsync(fp.fileno())
        os.replace(new, path)
    finally:
        if created:
            new.unlink(missing_ok=True)


def busy_graphics():
    """Check only known render-heavy processes before using the default adapter."""
    tasklist = Path(os.environ.get("SystemRoot", r"C:\Windows")) / "System32" / "tasklist.exe"
    p = subprocess.run([str(tasklist), "/fo", "csv", "/nh"], timeout=8, capture_output=True,
                       encoding="utf-8", errors="replace", creationflags=HIDDEN, check=True)
    names = {row[0].casefold() for row in csv.reader(io.StringIO(p.stdout)) if len(row) >= 2}
    known = {"ipastudio.exe"}
    local = Path(__file__).with_name("busy_programs.txt")  # optional, one more program per line, never published
    if local.is_file():
        known.update(local.read_text(encoding="utf-8").casefold().split())
    return sorted(n for n in names if n in known
                  or n.startswith("ipa-runner") and n.endswith(".exe"))


def as_text(output):
    if isinstance(output, bytes):
        return output.decode("utf-8", errors="replace")
    return output or ""


def unchanged(probe, digest):
    try:
        return file_sha256(probe) == digest
    except OSError:
        return False


def hidden_hwnd_failure(name, marker, stdout, stderr):
    prefix, expected, diagnostics = HIDDEN_HWND_EVIDENCE[name]
    lines = stdout.splitlines()
    if lines.count(marker) != 1:
        return "missing or duplicate hidden HWND completion marker"
    milestones = tuple(line for line in lines if line.startswith(prefix) or line == marker)
    if milestones != (*expected, marker):
        return "hidden HWND milestones missing or out of order"
    if tuple(line for line in stderr.splitlines() if line.strip()) != diagnostics:
        return "unexpected hidden HWND diagnostics"
    return None


def run_suite(probe, out, devices, timeout=45, *, invoke=subprocess.run, check_busy=busy_graphics,
              progress=lambda _entry: None, software_growth=False, candidate_graphics=False, debug_layer=False,
              hidden_hwnd_integration=False, no_desktop=False):
    if hidden_hwnd_integration and (software_growth or candidate_graphics):
        raise ValueError("hidden HWND mode must run separately from the offscreen options")
    if no_desktop and not hidden_hwnd_integration:
        raise ValueError("--no-desktop applies only to --hidden-hwnd-integration")
    software_growth = software_growth or candidate_graphics
    checks = HIDDEN_HWND_CHECKS if hidden_hwnd_integration else CHECKS + ((SOFTWARE_GROWTH,) if software_growth else ())
    if candidate_graphics:
        checks += CANDIDATE_GRAPHICS
    digest = file_sha256(probe)
    out.mkdir(exist_ok=False)
    scratch = out / "temp"
    scratch.mkdir()
    result_path = out / "result.json"
    summary = dict(schema=1, probe=probe.name, probe_path=str(probe), sha256=digest, devices=list(devices),
                   planned_checks=len(devices)*len(checks), software_growth=software_growth,
                   candidate_graphics=candidate_graphics, debug_layer=debug_layer,
                   hidden_hwnd_integration=hidden_hwnd_integration, no_desktop=no_desktop, started_utc=utc(),
                   complete=False, passed=False, checks=[], skipped=[], pending=None)
    checkpoint(result_path, summary)
    try:
        for device in devices:
            if no_desktop:
                entry = dict(device=device, reason="caller declares no available Windows desktop")
                summary["skipped"].append(entry)
                checkpoint(result_path, summary)
                progress(entry)
                continue
            if device == "default":
                try:
                    busy = check_busy()
                    reason = "active graphics process: " + ", ".join(busy) if busy else None
                except (OSError, subprocess.SubprocessError):
                    reason = "could not check for known busy graphics processes"
                if reason:
                    entry = dict(device=device, reason=reason)
                    summary["skipped"].append(entry)
                    checkpoint(result_path, summary)
                    progress(entry)
                    continue
            env = dict(os.environ, TEMP=str(scratch), TMP=str(scratch), TMPDIR=str(scratch))
            for key in ("IPA_D3D12_DEBUG", "IPA_D3D12_DRED", "IPA_D3D12_WARP", "IPA_TRACE_OVERLAY",
                        "IPA_D3D12_COALESCE_SNAPSHOT_SOURCE", "IPA_D3D12_TRANSIENT_OVERLAY_UPLOAD"):
                env.pop(key, None)
            if device == "warp":
                env["IPA_D3D12_WARP"] = "1"
            if debug_layer:
                env["IPA_D3D12_DEBUG"] = "1"
            for name, arguments, marker in checks:
                if hidden_hwnd_integration and not unchanged(probe, digest):
                    summary.update(blocker="probe changed before next check", probe_unchanged=False,
                                   finished_utc=utc())
                    checkpoint(result_path, summary)
                    return summary
                log = out / f"{device}-{name}.log"
                summary["pending"] = {"device": device, "name": name, "log": log.name}
                checkpoint(result_path, summary)
                started = perf_counter()
                status, out_text, err_text = None, "", ""
                failure = None
                try:
                    p = invoke([str(probe), *arguments], cwd=probe.parent, env=env, timeout=timeout,
                               capture_output=True, encoding="utf-8", errors="replace", creationflags=HIDDEN)
                    status, out_text, err_text = p.returncode, as_text(p.stdout), as_text(p.stderr)
                    if status:
                        failure = "nonzero exit"
                    elif (debug_layer or hidden_hwnd_integration) and "[D3D12] error" in err_text:
                        failure = "D3D12 validation error"
                    elif hidden_hwnd_integration:
                        failure = hidden_hwnd_failure(name, marker, out_text, err_text)
                    elif marker not in out_text:
                        failure = "missing completion marker"
                except subprocess.TimeoutExpired as exc:
                    failure, out_text, err_text = "timeout", as_text(exc.stdout), as_text(exc.stderr)
                except OSError as exc:
                    failure, err_text = "could not start probe", str(exc)
                with log.open("x", encoding="utf-8", newline="\n") as fp:
                    fp.write(f"exit_code={status}\nfailed={failure}\n[stdout]\n{out_text}\n[stderr]\n{err_text}\n")
                    fp.flush()
                    os.fsync(fp.fileno())
                entry = dict(device=device, name=name, argument=list(arguments), log=log.name, exit_code=status,
                             elapsed_ms=round((perf_counter() - started) * 1000, 1),
                             passed=failure is None, failure=failure)
                summary["checks"].append(entry)
                summary["pending"] = None
                checkpoint(result_path, summary)
                progress(entry)
    except KeyboardInterrupt:
        summary["interrupted_utc"] = utc()
        checkpoint(result_path, summary)
        raise

    summary["probe_unchanged"] = unchanged(probe, digest)
    if hidden_hwnd_integration and not summary["probe_unchanged"]:
        summary["blocker"] = "probe changed before report completion"
    summary["finished_utc"] = utc()
    summary["complete"] = True
    summary["passed"] = (summary["probe_unchanged"] and not summary["skipped"]
                         and len(summary["checks"]) == summary["planned_checks"]
                         and all(entry["passed"] for entry in summary["checks"]))
    checkpoint(result_path, summary)
    return summary


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--probe", type=Path, required=True)
    parser.add_argument("--out", type=Path, help="new directory within .build/reports")
    parser.add_argument("--device", choices=("warp", "default", "both"), default="warp")
    parser.add_argument("--timeout", type=int, default=45, help="seconds per check (1 to 600)")
    parser.add_argument("--software-growth", action="store_true",
                        help="also require the large software-resize check (probe stage 208 or later)")
    parser.add_argument("--candidate-graphics", action="store_true",
                        help="require the complete host pixel matrix (probe stage 219 or later)")
    parser.add_argument("--hidden-hwnd-integration", action="store_true",
                        help="run only the three owned hidden HWND integration checks")
    parser.add_argument("--no-desktop", action="store_true",
                        help="record a non-passing skip if the caller already knows no Windows desktop is available")
    parser.add_argument("--debug-layer", action="store_true",
                        help="require the D3D12 debug layer and fail on reported validation errors")
    args = parser.parse_args(argv)
    if os.name != "nt" or not 1 <= args.timeout <= 600:
        parser.error("requires Windows and a timeout from 1 to 600 seconds")
    devices = ("warp", "default") if args.device == "both" else (args.device,)

    def show(entry):
        if "passed" in entry:
            print("PASS" if entry["passed"] else "FAIL", entry["device"], entry["name"], flush=True)
        else:
            print("SKIP", entry["device"], entry["reason"], flush=True)

    try:
        probe, out = project_paths(ROOT.resolve(), args.probe, args.out)
        print("Reports:", out, flush=True)
        data = run_suite(probe, out, devices, args.timeout, progress=show, software_growth=args.software_growth,
                         candidate_graphics=args.candidate_graphics, debug_layer=args.debug_layer,
                         hidden_hwnd_integration=args.hidden_hwnd_integration, no_desktop=args.no_desktop)
    except KeyboardInterrupt:
        return 130
    except (OSError, ValueError) as exc:
        parser.error(str(exc))
    passed = sum(e["passed"] for e in data["checks"])
    if data.get("blocker"):
        print("STOP", data["blocker"], flush=True)
    print(f"{passed}/{len(data['checks'])} executed checks passed; skipped devices: {len(data['skipped'])}")
    return 0 if data["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
