#!/usr/bin/env python3
"""Verify an existing project-owned Windows Release overlay fixture build only."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
from datetime import datetime, timezone
from dataclasses import dataclass

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts"))
from build_cpu import run_build

# No device-creating or graphics runtime-linked targets, and no candidate timing experiments.
PLAN = (
    ("srv", "overlay-srv-table-cpu-probe",
     ("overlay-srv-cpu: fresh_tables=3 replacements=2 real_slots=9 null_slots=6 stale_tails_cleared=1",
      "overlay-srv-cpu: bad_preflights=6 writes_on_bad=0 exact_max_handle=1 device=0")),
    ("bitmap", "overlay-bitmap-preflight-cpu-probe",
     ("overlay-bitmap-cpu: legacy_plane=1 gpu_only=1 ordered_planes=3 accepted_limit=128 max_fake_metadata_bytes=1073741824",
      "overlay-bitmap-cpu: invalid_cases=8 recording_after_invalid=0 later_plane_preflight=1 no_device_or_payload_allocation=1")),
    ("upload", "overlay-upload-transaction-cpu-probe",
     ("overlay-upload-cpu: fake_map_failed=1 prior_state_bytes_preserved=1 staged_scope_released=1 failed_copy_calls=0",
      "overlay-upload-cpu: full_retry=1 full_active_bytes=80 dirty_active_bytes=36 dirty_flush=68:208 old_visible_cleared=1 device=0")),
    ("coverage", "overlay-bitmap-coverage-cpu-probe",
     ("overlay-coverage-cpu: shapes=8190 exact_block_anchors=5 nonzero_halo_conservative=1",
      "overlay-coverage-cpu: full_active_bytes=2304 zero_keeps_uploaded_coverage=1 union_active_bytes=952 flush=572:3780 shrink_full_bytes=576 padding_intact=1 device=0")),
    ("present", "present-overlay-preflight-cpu-probe",
     ("present-preflight-cpu: invalid_trials=6 base_copy_routes=3 retained_routes=3 old_retry_blocked=6 old_prior_plane_publications=2 fixed_invalid_mutations=0 fixed_retries=6",
      "present-preflight-cpu: base_only=4 single=1 texture_token=1 valid_mask_token=1 mask_missing_rgba=1 backdrop_precedence=1 plane_limit=1 renderer_device=0")),
    ("heap", "overlay-heap-transaction-cpu-probe",
     ("overlay-heap-cpu: old_lost_heap_with_stale_capacity=1 failed_steps=3 unchanged_published_state=3 retired_provisional=1 real_owned_vector_alloc_throw=1",
      "overlay-heap-cpu: in_capacity_reuses=3 replacement_clears_both_flags=1 bitmap_payload_retained=1 bad_extents=4 missing_handle_recovers=1 device=0")),
    ("copy", "overlay-copy-footprint-cpu-probe",
     ("overlay-copy-cpu: edge_dst=2:1:0 edge_box=2:1:0:5:3:1 edge_written=264:532 edge_intervals=264:276+520:532 unpadded_last_byte=1 immutable_plan=1",
      "overlay-copy-cpu: full_null_box=1 full_bytes=532 partial_dst=1:1:0 partial_box=1:1:0:4:3:1 written=260:528 changed_intervals=260:272+516:528 complete_rgba=60 padding_intact=1",
      "overlay-copy-cpu: bad_metadata=16 fake_allocations_for_bad=0 alternate_padded=3 max_metadata_only_bytes=1073741824 device=0")),
    ("region", "backdrop-region-cpu-probe",
     ("backdrop-region-cpu: exact_legacy_cases=22400",
      "backdrop-region-cpu: extreme_cases=9 former_unsafe_conversion=1 former_unsafe_add=1 former_unsafe_align=1 anisotropic_preserved=1 no_legacy_ub_executed=1",
      "backdrop-region-cpu: odd_surface_golden=1 float_rounding_golden=1",
      "backdrop-region-cpu: invalid_metadata_cases=10 device=0")),
)
SCOPE = "Project-owned Windows overlay CPU probes only; no renderer window or device"
@dataclass(frozen=True)
class FixtureSuite:
    name: str
    scope: str
    plan: tuple
    force_macro: str = ""
    forced: tuple = ()
    sources: tuple = ()
    route_macro: str = ""
    counted: tuple = ()
    distinct_programs: bool = False
    bind_object_output: bool = False


OVERLAY = FixtureSuite("overlay", SCOPE, PLAN)

SUFFIX = re.compile(r"[A-Za-z0-9_-]{0,45}")
SHA = re.compile(r"[0-9a-f]{64}")
NO_DIGEST = object()
IMPORT_DLL = re.compile(rb"(?mi)^[ \t]+([a-z0-9._-]+[.]dll)[ \t\r]*$")
CRT_DLL = re.compile(rb"(?:kernel32|msvcp140(?:_[0-9]+)?|vcruntime140(?:_[0-9]+)?|ucrtbase|api-ms-win-crt-[a-z0-9-]+)[.]dll")


def need(condition, detail):
    if not condition:
        raise ValueError(detail)


def stamp():
    return datetime.now(timezone.utc).isoformat(timespec="seconds")


def digest(raw):
    return hashlib.sha256(raw).hexdigest()


def file_digest(file):
    return digest(file.read_bytes())


def reports_dir():
    p = ROOT / ".build" / "reports"
    need(p.resolve() == p and p.is_dir(), "expected project-owned .build/reports")
    return p


def confined(path, boundary):
    p = path.absolute()
    need(p.is_relative_to(boundary) and p != boundary and p.resolve() == p,
         "expected a canonical path under the selected project report directory")
    return p


def raw_receipt(root, name, sha=NO_DIGEST):
    need(isinstance(name, str) and not Path(name).is_absolute(), "expected relative receipt path")
    need(all(part not in ("", ".", "..") for part in name.split("/")), "invalid receipt path")
    p = confined(root / name, root)
    result = p.read_bytes()
    if sha is not NO_DIGEST:
        need(isinstance(sha, str) and SHA.fullmatch(sha) and digest(result) == sha,
             f"receipt is missing or modified: {name}")
    return result


def json_bytes(data):
    return (json.dumps(data, indent=2, sort_keys=True) + "\n").encode("utf-8")


def unpack(raw):
    def unique(pairs):
        out = dict(pairs)
        need(len(out) == len(pairs), "duplicate key in an overlay receipt")
        return out
    data = json.loads(raw.decode("utf-8"), object_pairs_hook=unique)
    need(isinstance(data, dict), "expected receipt object")
    return data


def atomic_new(path, raw):
    tmp = path.with_name(path.name + ".pending")
    need(not path.exists(), "do not replace existing overlay evidence")
    with tmp.open("xb") as file:
        file.write(raw)
        file.flush()
        os.fsync(file.fileno())
    tmp.rename(path)  # Windows no-replace rename; temp and receipt are on the same volume.


def imports(raw):
    bins = sorted({name.lower() for name in IMPORT_DLL.findall(raw)})
    need(b"kernel32.dll" in bins and all(CRT_DLL.fullmatch(n) for n in bins),
         "probe imports are not limited to the approved CRT/kernel set")
    return [name.decode("ascii") for name in bins]


def validate_graph(raw, suffix, suite=OVERLAY):
    rows = [line for line in raw.replace(b"/", bytes([92])).splitlines() if line.strip()]
    need(len(rows) == 2*len(suite.plan), "unexpected explicit target dependency closure")
    for role, target, _ in suite.plan:
        is_forced = target in suite.forced
        stem = target.removesuffix("-cpu-probe")
        filename = dict(suite.sources).get(target,stem.replace("-", "_") + "_cpu.cpp")
        src = filename.encode("ascii")
        binary = (target + suffix + ".exe").encode("ascii")
        own = target.encode("ascii") + b".dir"
        commands = [line for line in rows if own in line and src in line and b"-c " in line]
        need(len(commands) == 1 and any(binary in line for line in rows),
             f"explicit CPU command missing for {role}")
        if suite.bind_object_output:
            # The Windows Ninja command describes this checkout's exact test source.
            source_arg = commands[0].rsplit(b"-c ", 1)[1].strip().strip(b'"')
            expected_src = str(ROOT / "tests" / filename).replace("/", "\\").encode("utf-8")
            compiled = re.search(rb'(?i)(?:^|[ \t])\\fo(?:"([^"]+)"|([^ \t"]+))(?=[ \t]|$)', commands[0])
            obj = (compiled[1] or compiled[2]) if compiled else b""
            own_prefix = b"CMakeFiles\\" + own + b"\\"
            need(source_arg.lower() == expected_src.lower() and obj.startswith(own_prefix) and
                 obj.endswith(b"\\" + src + b".obj"), f"unexpected compile source or object for {role}")
            output = rb'(?i)(?:^|[ \t])\\out:"?' + re.escape(binary) + rb'(?=[" \t]|$)'
            obj_input = rb'(?:^|[ \t])"?' + re.escape(obj) + rb'"?(?=[ \t]|$)'
            links = [line for line in rows if re.search(output, line)]
            need(len(links)==1 and re.search(obj_input, links[0]) and
                 len(re.findall(rb'(?i)\.obj(?=[" \t]|$)', links[0])) == 1,
                 f"explicit CPU linker object/output mismatch for {role}")
        def expected_definition(macro, enable):
            token = re.escape(macro.encode("ascii"))
            found = re.findall(rb"(?<!\S)(?:-D|/D)"+token+rb"(?:=([^\s]+))?(?!\S)",commands[0])
            need(found==([b"1"] if enable else []),f"wrong compile mode for {role}: {macro}")
        if suite.force_macro:
            expected_definition(suite.force_macro,is_forced)
        if suite.route_macro:
            expected_definition(suite.route_macro,target in suite.counted)
    need(not re.search(rb"(?i)ipa-runner|ipa_overlay_shader_builder|native\\src\\[^.\r\n]+[.]cpp", raw),
         "explicit graph includes a production or shader-builder command")


def exact(raw, expected):
    try:
        return raw.decode("ascii").splitlines() == list(expected)
    except UnicodeError:
        return False


def run_child(argv, deadline):
    return run_build(argv, cwd=ROOT, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                     stderr=subprocess.PIPE, timeout=deadline, check=False)


def prepare(build, suite=OVERLAY):
    cache = confined(build / "CMakeCache.txt", build)
    values = dict(line.split("=", 1) for line in cache.read_text("utf-8-sig").splitlines()
                  if "=" in line and not line.startswith(("#", "//")))
    need(Path(values["CMAKE_HOME_DIRECTORY:INTERNAL"]).resolve() == ROOT / "native", "wrong source checkout")
    need(values["CMAKE_BUILD_TYPE:STRING"] == "Release" and values["CMAKE_GENERATOR:INTERNAL"] == "Ninja",
         "expected a local Ninja Release build")
    suffix = values["IPA_VM_PROBE_SUFFIX:STRING"]
    need(SUFFIX.fullmatch(suffix), "invalid probe suffix")
    ninja = confined(build / "build.ninja", build).read_text("utf-8-sig")
    default = [line for line in ninja.splitlines() if line.startswith("build all: phony")]
    need(len(default) == 1 and all(t not in default[0] for _, t, _ in suite.plan), "expected opt-in targets")
    cl = Path(values["CMAKE_CXX_COMPILER:STRING"]).resolve()
    linker = Path(values["CMAKE_LINKER:FILEPATH"]).resolve()
    pf = tuple(Path(os.environ[k]).resolve() for k in ("ProgramFiles", "ProgramFiles(x86)") if os.environ.get(k))
    need(any(cl.is_relative_to(folder) for folder in pf) and cl.name.casefold() == "cl.exe" and
         linker.parent == cl.parent and linker.name.casefold() == "link.exe", "expected the installed MSVC toolchain")
    dump = cl.with_name("dumpbin.exe")
    need(dump.resolve() == dump and dump.is_file(), "installed MSVC dumpbin missing")
    found = [value for key, value in values.items() if key.startswith("CMAKE_MAKE_PROGRAM:")]
    need(len(found) == 1, "expected exactly one CMake Ninja tool path")
    ninja_path = Path(found[0]).resolve()
    need(any(ninja_path.is_relative_to(folder) for folder in pf) and ninja_path.name.casefold() == "ninja.exe"
         and ninja_path.is_file(), "expected the installed Ninja tool")
    closed = run_child([str(ninja_path), "-C", str(build), "-t", "commands", *(t for _, t, _ in suite.plan)], 30)
    need(closed.returncode == 0 and not closed.stderr, "cannot inspect explicit Ninja target graph")
    validate_graph(closed.stdout, suffix, suite)
    items, texts = [], []
    for role, target, _ in suite.plan:
        exe = confined(build / (target + suffix + ".exe"), build)
        want = file_digest(exe)
        report = run_child([str(dump), "/IMPORTS", str(exe)], 30)
        need(report.returncode == 0 and not report.stderr and file_digest(exe) == want,
             f"cannot verify import receipt for {role}")
        raw = report.stdout
        items.append(dict(role=role, target=target, program=exe.relative_to(ROOT).as_posix(),
                          program_sha256=want, import_sha256=digest(raw), imports=imports(raw)))
        texts.append(raw)
    if suite.distinct_programs:
        need(len({i["program_sha256"] for i in items})==len(items),"expected distinct fixture executables")
    return (dict(schema=1, scope=suite.scope, build=build.relative_to(ROOT).as_posix(),
                 suffix=suffix, inputs=items, graph_sha256=digest(closed.stdout)),
            texts, closed.stdout)


class PublicationInterrupted(RuntimeError):
    def __init__(self, verified, error):
        super().__init__(str(error))
        self.verified = verified


def execute(build, out, suite=OVERLAY):
    need(os.name == "nt", "probe execution requires Windows")
    inv, import_logs, graph = prepare(build, suite)
    verified = 0
    def publish(path, raw):
        try:
            atomic_new(path, raw)
        except (OSError, ValueError) as error:
            raise PublicationInterrupted(verified, error) from error
    events = out / "events"
    try:
        out.mkdir()
        events.mkdir()
    except OSError as error:
        raise PublicationInterrupted(verified, error) from error
    for item, raw in zip(inv["inputs"], import_logs, strict=True):
        publish(out / (item["role"] + ".imports.log"), raw)
    publish(out / "target-graph.log", graph)
    invented = json_bytes(inv)
    # The manifest does not authenticate arbitrary builds. Only use this runner on locally built fixtures.
    publish(out / "inventory.json", invented)
    bind = digest(invented)
    previous = None
    count = 0
    terminal = "passed"

    def note(phase, role, **fields):
        nonlocal previous, count
        count += 1
        data = dict(inventory_sha256=bind, previous_sha256=previous, number=count,
                    phase=phase, role=role, now_utc=stamp(), **fields)
        payload = json_bytes(data)
        atom = events / f"{count:04d}"
        line = f"# Owned {suite.name} CPU acceptance\n\n{phase}: {role or 'suite'} ({data['now_utc']}).\n\n"
        line += f"Previously verified CPU receipts: {verified}/{len(suite.plan)}.\n"
        line += "This note is committed only with the JSON receipt of the same number.\n"
        publish(atom.with_suffix(".md"), line.encode("utf-8"))
        publish(atom.with_suffix(".json"), payload)
        previous = digest(payload)

    for (role, target, required), item in zip(suite.plan, inv["inputs"], strict=True):
        note("start", role)
        stdout = stderr = b""
        exit_code = None
        try:
            exe = confined(ROOT / item["program"], build)
            need(file_digest(exe) == item["program_sha256"], "probe changed after preflight")
            result = run_child([str(exe)], 45)
            stdout, stderr, exit_code = result.stdout, result.stderr, result.returncode
            need(file_digest(exe) == item["program_sha256"], "probe changed while running")
            need(exit_code == 0 and not stderr and exact(stdout, required), "probe output did not match exact receipt")
        except (OSError, ValueError, RuntimeError, subprocess.TimeoutExpired) as error:
            if isinstance(error, subprocess.TimeoutExpired):
                stdout, stderr = error.stdout or b"", error.stderr or b""
            status, why = "failed", str(error)
        else:
            status, why = "passed", None
        publish(out / (role + ".stdout.log"), stdout)
        publish(out / (role + ".stderr.log"), stderr)
        note("receipt", role, status=status, exit_code=exit_code, stdout_sha256=digest(stdout),
             stderr_sha256=digest(stderr), error=why)
        if status == "passed":
            verified += 1
        if status == "failed":
            terminal = "failed"
            break
    note("terminal", None, status=terminal, verified=verified)
    return verified, terminal


def event_names(directory, planned=len(PLAN)):
    if not directory.exists():
        return []
    directory = confined(directory, directory.parent)
    found = sorted(x.name for x in directory.iterdir() if re.fullmatch(r"[0-9]+[.]json", x.name))
    need(found == [f"{i:04d}.json" for i in range(1, len(found)+1)] and len(found) <= 2*planned+1,
         "overlay event journal numbering gap")
    return found


def inspect(out, suite=OVERLAY):
    inventory = out / "inventory.json"
    if not inventory.exists():
        return 2, dict(state="incomplete", verified=0, note="no committed inventory")
    source = raw_receipt(out, "inventory.json")
    inv = unpack(source)
    inv_hash = digest(source)
    build = confined(ROOT / inv["build"], reports_dir())
    suffix = inv["suffix"]
    need(inv["schema"] == 1 and inv["scope"] == suite.scope and SUFFIX.fullmatch(suffix), "unexpected overlay inventory")
    need(isinstance(inv["inputs"], list) and len(inv["inputs"]) == len(suite.plan), "wrong inventory size")
    validate_graph(raw_receipt(out, "target-graph.log", inv["graph_sha256"]), suffix, suite)
    if suite.distinct_programs:
        need(len({i["program_sha256"] for i in inv["inputs"]})==len(inv["inputs"]),"duplicate archived fixture executable digest")
    missing = 0
    for (role, target, _), item in zip(suite.plan, inv["inputs"], strict=True):
        exe = confined(build / (target + suffix + ".exe"), build)
        need(item["role"] == role and item["target"] == target and item["program"] == exe.relative_to(ROOT).as_posix(),
             "wrong probe role or path in inventory")
        need(isinstance(item["program_sha256"], str) and SHA.fullmatch(item["program_sha256"]), "invalid probe hash")
        if exe.is_file():
            need(file_digest(exe) == item["program_sha256"], "recorded probe content changed")
        else:
            missing += 1
        details = raw_receipt(out, role + ".imports.log", item["import_sha256"])
        need(imports(details) == item["imports"], "import receipt disagrees with inventory")
    ev = out / "events"
    names = event_names(ev,len(suite.plan))
    previous = None
    complete = 0
    started = None
    failed = terminal = False
    for index, name in enumerate(names, 1):
        payload = raw_receipt(out, "events/" + name)
        event = unpack(payload)
        need(event["number"] == index and event["inventory_sha256"] == inv_hash and event["previous_sha256"] == previous,
             "overlay event chain mismatch")
        previous = digest(payload)
        phase = event["phase"]
        if phase == "terminal":
            wanted = "failed" if failed else "passed"
            need(index == len(names) and not started and (failed or complete == len(suite.plan)) and
                 event["role"] is None and event["status"] == wanted and event["verified"] == complete,
                 "invalid terminal overlay receipt")
            terminal = True
            continue
        need(not failed and complete < len(suite.plan), "additional execution appears after terminal state")
        role, _, markers = suite.plan[complete]
        need(event["role"] == role, "wrong overlay fixture order")
        if phase == "start":
            need(started is None, "fixture started without completing predecessor")
            started = role
        else:
            need(phase == "receipt" and started == role, "no corresponding fixture start")
            stdout = raw_receipt(out, role + ".stdout.log", event["stdout_sha256"])
            stderr = raw_receipt(out, role + ".stderr.log", event["stderr_sha256"])
            status, exit_code = event["status"], event["exit_code"]
            if status == "passed":
                need(type(exit_code) is int and exit_code == 0 and not stderr and exact(stdout, markers),
                     "passing receipt evidence is not exact")
                complete += 1
            else:
                need(status == "failed" and isinstance(event["error"], str) and
                     (exit_code is None or type(exit_code) is int), "invalid failed overlay receipt")
                failed = True
            started = None
    if event_names(ev,len(suite.plan)) != names or raw_receipt(out, "inventory.json") != source or (
            names and digest(raw_receipt(out, "events/" + names[-1])) != previous):
        return 2, dict(state="incomplete", verified=complete, note="overlay evidence changed during read")
    status = "failed" if terminal and failed else "verified" if terminal else "incomplete"
    return {"failed":1,"verified":0,"incomplete":2}[status], dict(
        state=status, verified=complete, planned=len(suite.plan), events=len(names), started=started,
        recorded_probe_files_missing=missing, terminal=terminal, executing_now="not_checked")


def main(suite=OVERLAY):
    parser = argparse.ArgumentParser(description=suite.scope)
    sub = parser.add_subparsers(dest="mode", required=True)
    sub.add_parser("targets", help="print exactly the opt-in build target names")
    run = sub.add_parser("run", help="verify and execute the specified locally built fixture set")
    run.add_argument("build", type=Path)
    run.add_argument("new_report", type=Path)
    read = sub.add_parser("inspect", help="read immutable report without executing a fixture")
    read.add_argument("report", type=Path)
    opt = parser.parse_args()
    if opt.mode == "targets":
        print("\n".join(t for _, t, _ in suite.plan))
        return 0
    try:
        root = reports_dir()
        if opt.mode == "run":
            build = confined(opt.build, root)
            out = confined(opt.new_report, root)
            need(not out.is_relative_to(build) and not out.exists() and out.parent.is_dir(),
                 "select a new report folder separate from the compiler tree")
            n, verdict = execute(build, out, suite=suite)
            print(f"owned-{suite.name} CPU gate: {verdict} native={n} device=0")
            return 0 if verdict == "passed" else 1
        out = confined(opt.report, root)
        need(out.is_dir(), "expected an existing overlay report folder")
        code, verdict = inspect(out, suite=suite)
        print(json.dumps(verdict, sort_keys=True))
        return code
    except PublicationInterrupted as error:
        print(json.dumps(dict(state="incomplete", verified=error.verified, terminal=False,
                              note="overlay evidence publication interrupted", error=str(error)),
                         ensure_ascii=True), file=sys.stderr)
        return 2
    except (OSError, ValueError, KeyError, TypeError, RuntimeError, subprocess.TimeoutExpired) as error:
        print(json.dumps(dict(state="invalid", error=str(error)), ensure_ascii=True), file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
