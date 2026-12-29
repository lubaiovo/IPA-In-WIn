#!/usr/bin/env python3
"""Run the opt-in Windows owned capture tests from two local CMake builds.

Only allowlisted probe filenames and project-owned verifier scripts are used.
No build, formal runner, real device, window or system input is used by default.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
from datetime import datetime, timezone

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts"))
from build_cpu import run_build

BOTH = ("picture-preview-composition-probe", "frame-bmp-cpu-probe", "capture-pipeline-rgb10-cpu-probe")
SSE_ONLY = ("capture-rows-cpu-probe", "capture-file-cpu-probe", "capture-file-fault-cpu-probe",
            "frame-summary-timestamps-cpu-probe")
HIDDEN = "hidden-picture-placement-probe"


def require(condition, detail):
    if not condition:
        raise ValueError(detail)


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def stamp():
    return datetime.now(timezone.utc).isoformat(timespec="seconds")


def under(path, root):
    resolved = path.resolve()
    require(resolved.is_relative_to(root) and resolved != root, f"path outside owned report folder: {path}")
    return resolved


def required_targets(own_hidden):
    return {"sse2": BOTH + SSE_ONLY + ((HIDDEN,) if own_hidden else ()), "scalar-lut": BOTH}


def load_build(base, mode, names):
    build = under(base / ("build-" + mode), base)
    cache = under(build / "CMakeCache.txt", build)
    require(build.is_dir() and cache.is_file(), f"missing {mode} CMake build")
    values = dict(line.split("=", 1) for line in cache.read_text(encoding="utf-8-sig").splitlines()
                  if "=" in line and not line.startswith(("//", "#")))
    require(Path(values["CMAKE_HOME_DIRECTORY:INTERNAL"]).resolve() == ROOT / "native",
            f"{mode} has a different CMake source checkout")
    require(values["CMAKE_BUILD_TYPE:STRING"] == "Release", f"{mode} is not a Release build")
    require(values["IPA_FRAME_PREVIEW_CPU_FORCE_SCALAR:BOOL"] == ("ON" if mode == "scalar-lut" else "OFF"),
            f"{mode} CMake backend does not match")
    suffix = values["IPA_VM_PROBE_SUFFIX:STRING"]
    require(re.fullmatch(r"[A-Za-z0-9_-]{0,45}", suffix) is not None, "unsafe probe build suffix")
    ninja = under(build / "build.ninja", build).read_text(encoding="utf-8-sig")
    default = [x for x in ninja.splitlines() if x.startswith("build all: phony")]
    require(len(default) == 1 and all(name not in default[0] for name in names),
            "allowlisted probes must all be excluded from the default build")

    binary = {}
    for name in names:
        nominal = build / (name + suffix + ".exe")
        path = under(nominal, build)
        require(path == nominal and path.is_file(), f"missing or aliased allowlisted probe: {nominal.name}")
        binary[name] = (path, sha(path))
    return binary


def exclusive(path, bytes_):
    with path.open("xb") as stream:
        stream.write(bytes_)
        stream.flush()
        os.fsync(stream.fileno())


class CheckpointPublicationError(RuntimeError):
    pass


def checkpoint(out, summary, note, generation):
    # A reader may be holding any old file open on Windows. Never replace a
    # published filename. Close and fsync temps before no-replace rename.
    journal=out / "host-capture-journal"
    stem=f"{generation:04d}"
    entry=dict(summary, generation=generation)
    pending=journal / (stem+".pending.json")
    exclusive(pending, (json.dumps(entry,indent=2)+"\n").encode("utf-8"))
    pending.rename(journal / (stem+".json"))
    note_file=journal / (stem+".pending.md")
    text="# Owned Windows host capture acceptance\n\n"+note+"\n\n"
    text+="\n".join(f"- {item['name']}: {item['status']}" for item in summary["probes"])+"\n"
    exclusive(note_file,text.encode("utf-8"))
    note_file.rename(journal / (stem+".md"))


def mode_steps(mode, own_hidden):
    expect = "--expect-sse2" if mode == "sse2" else "--expect-scalar"
    steps = [
        ("picture", "picture-preview-composition-probe", (expect,), "pixel_pairs=726", None),
        ("memory-bmp", "frame-bmp-cpu-probe", (expect,), "exact_3x2=6", None),
        ("pipeline", "capture-pipeline-rgb10-cpu-probe", (expect,), "early_late_equal=1", "s324-owned-" + mode),
    ]
    if mode == "sse2":
        steps.insert(1, ("placement-mock", "picture-preview-composition-probe", ("--verify-placement",),
                         "legacy_equal=32774", None))
        steps += [
            ("packed-rows", "capture-rows-cpu-probe", (), "bmp_exact=1", None),
            ("file", "capture-file-cpu-probe", (), "collisions_rejected=1", "s321-author-fixtures"),
            ("file-fault", "capture-file-fault-cpu-probe", (), "remaining_files=0", "s323-author-faults"),
            ("summary-fixture", "frame-summary-timestamps-cpu-probe", (), "[fixture] no-accepted", None),
        ]
        if own_hidden:
            steps.append(("private-hidden-placement", HIDDEN, (), "private fixture destroyed", None))
    return steps


def complete(out, binaries, own_hidden):
    items = []
    artifacts = {}
    summary = {"journal_version": 2, "status": "running", "started_utc": stamp(),
               "owned_hidden_placement_requested": own_hidden,
               "probes": items, "artifacts": artifacts, "native_count": 0, "downstream_python_count": 0}

    (out / "host-capture-journal").mkdir()
    exclusive(out / "progress.md", b"# Owned Windows host capture acceptance\n\n"
              b"See the newest numbered Markdown in host-capture-journal. Prior generations are not replaced.\n")
    generation=0

    def commit(note, payload=None):
        nonlocal generation
        try:
            checkpoint(out, summary if payload is None else payload, note, generation+1)
        except OSError as problem:
            # Preserve previous committed generations and do not try a
            # terminal re-publication via a failed pending file.
            raise CheckpointPublicationError(f"could not publish checkpoint generation {generation+1}: {problem}") from problem
        generation+=1

    def run(name, command, marker, kind, binary_id=None):
        log = out / (name + ".log")
        record = {"name": name, "kind": kind, "status": "running", "log": log.name}
        if binary_id is not None:
            path, old_hash = binary_id
            require(sha(path) == old_hash, f"probe changed since preflight: {path.name}")
            record["executable"] = path.relative_to(ROOT).as_posix()
            record["exe_sha256"] = old_hash
        items.append(record)
        commit(f"Started {name} at {stamp()}.")
        try:
            result = run_build(command, cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                               timeout=90, check=False)
            raw = result.stdout or b""
            exclusive(log, raw)
            record["exit_code"] = result.returncode
            record["log_sha256"] = sha(log)
            require(result.returncode == 0 and marker in raw.decode("utf-8", errors="replace"),
                    f"{name} failed or omitted its result: {log.name}")
            if binary_id is not None:
                require(sha(path) == old_hash, f"probe changed during check: {path.name}")
        except subprocess.TimeoutExpired as error:
            exclusive(log, error.stdout or b"")
            record["log_sha256"] = sha(log)
            record["status"] = "timeout"
            raise
        except Exception:
            record["status"] = "failed"
            raise
        record["status"] = "passed"
        if kind == "native":
            summary["native_count"] += 1
        else:
            summary["downstream_python_count"] += 1
        commit(f"Completed {name} at {stamp()}.")

    def verify(name, script, args, marker):
        path = ROOT / "tests" / script
        require(path.resolve() == path and path.is_file(), f"missing or aliased known verifier: {script}")
        run(name, [sys.executable, "-B", "-X", "utf8", str(path), *map(str, args)], marker, "downstream")

    try:
        for mode in ("sse2", "scalar-lut"):
            for name, binary, args, marker, owned_folder in mode_steps(mode, own_hidden):
                argv = [str(binaries[mode][binary][0]), *args]
                if owned_folder:
                    created = out / owned_folder
                    created.mkdir()
                    argv.append(str(created))
                run(f"{mode}-{name}", argv, marker, "native", binaries[mode][binary])

        verify("verify-summary", "verify_frame_summary_timestamps.py", [out / "sse2-summary-fixture.log"],
               "frame-summary-timestamps-cpu: exact=6")
        verify("verify-rgb10-reader", "verify_capture_pipeline_rgb10.py",
               [out / "s324-owned-sse2", out / "s324-owned-scalar-lut"], "owned_files=4")
        verify("verify-generated-content", "verify_synthetic_frame_content.py",
               ["--writer-bmp", out / "s321-author-fixtures/generated.bmp", "--output", out / "synthetic-content"],
               "presented=5 distinct=2 changes_including_initial=3")

        require({x.name for x in (out / "s321-author-fixtures").iterdir()} == {"generated.bmp"},
                "exclusive writer produced an unexpected artifact")
        require(not list((out / "s323-author-faults").iterdir()), "writer fault fixture left a file")
        for relative, count in (("s321-author-fixtures/generated.bmp", 70), ("s324-owned-sse2/early.bmp", 94),
                                ("s324-owned-sse2/late.bmp", 94), ("s324-owned-scalar-lut/early.bmp", 94),
                                ("s324-owned-scalar-lut/late.bmp", 94)):
            data = out / relative
            require(data.stat().st_size == count, f"unexpected size for {relative}")
            artifacts[relative] = {"bytes": count, "sha256": sha(data)}
        require(len({v["sha256"] for v in artifacts.values() if v["bytes"] == 94}) == 1,
                "RGB10 file identity differs between backends")
        require(summary["native_count"] == 11 + int(own_hidden) and summary["downstream_python_count"] == 3,
                "suite did not execute expected mode count")
        summary["status"] = "passed"
    except CheckpointPublicationError:
        raise
    except Exception as error:
        summary["status"] = "failed"
        summary["error"] = str(error)
    summary["finished_utc"] = stamp()
    summary["terminal_generation"]=generation+1
    final = out / "host-capture-result.json"
    temp = out / "host-capture-result.pending.json"
    exclusive(temp, (json.dumps(summary, indent=2) + "\n").encode("utf-8"))
    # Neither an in-flight JSON file nor a final without the terminal
    # checkpoint is accepted as finished by the read-only inspector.
    temp.rename(final)
    terminal=dict(summary, final_sha256=sha(final))
    commit(f"Finished with {summary['status']} at {summary['finished_utc']}.", terminal)
    return summary


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build_parent", type=Path, help="explicit parent of build-sse2 and build-scalar-lut")
    parser.add_argument("new_report", type=Path, help="fresh directory under the existing workspace .build/reports")
    parser.add_argument("--with-owned-hidden-placement", action="store_true",
                        help="explicitly allow the two never-shown private Win32 test windows")
    args = parser.parse_args()
    try:
        require(os.name == "nt", "this gate expects Windows probes")
        reports = under(ROOT / ".build" / "reports", ROOT)
        build = under(args.build_parent, reports)
        out = under(args.new_report, reports)
        require(out == args.new_report.absolute(), "report path must not be a symlink or alternate destination")
        require(not out.exists() and out.parent.is_dir(), "choose a fresh report directory with existing parent")
        require(all(not out.is_relative_to(build / ("build-" + m)) for m in ("sse2", "scalar-lut")),
                "report may not be written inside a compiler output directory")
        plan = required_targets(args.with_owned_hidden_placement)
        binaries = {mode: load_build(build, mode, names) for mode, names in plan.items()}
        out.mkdir()
        evidence = complete(out, binaries, args.with_owned_hidden_placement)
        if evidence["status"] != "passed":
            raise ValueError(evidence.get("error", "capture gate failed"))
    except (OSError, KeyError, ValueError, subprocess.TimeoutExpired, CheckpointPublicationError) as error:
        print(f"host-capture gate: {error}", file=sys.stderr)
        return 1
    print(f"host-capture gate: native={evidence['native_count']} "
          f"downstream={evidence['downstream_python_count']} owned_hidden={int(args.with_owned_hidden_placement)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
