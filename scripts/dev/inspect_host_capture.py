#!/usr/bin/env python3
"""Read-only verification of owned Windows host-capture results and journals."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[2]

# Manifest for s326 (no version) and s327 (journal version 1). Keep old
# order here if a future runner adds checks; never use names from a report.
SSE2 = (
    ("sse2-picture", "pixel_pairs=726"),
    ("sse2-placement-mock", "legacy_equal=32774"),
    ("sse2-memory-bmp", "exact_3x2=6"),
    ("sse2-pipeline", "early_late_equal=1"),
    ("sse2-packed-rows", "bmp_exact=1"),
    ("sse2-file", "collisions_rejected=1"),
    ("sse2-file-fault", "remaining_files=0"),
    ("sse2-summary-fixture", "[fixture] no-accepted"),
)
SCALAR = (
    ("scalar-lut-picture", "pixel_pairs=726"),
    ("scalar-lut-memory-bmp", "exact_3x2=6"),
    ("scalar-lut-pipeline", "early_late_equal=1"),
)
PYTHON = (
    ("verify-summary", "frame-summary-timestamps-cpu: exact=6"),
    ("verify-rgb10-reader", "owned_files=4"),
    ("verify-generated-content", "presented=5 distinct=2 changes_including_initial=3"),
)
ARTIFACTS = {
    "s321-author-fixtures/generated.bmp": 70,
    "s324-owned-sse2/early.bmp": 94,
    "s324-owned-sse2/late.bmp": 94,
    "s324-owned-scalar-lut/early.bmp": 94,
    "s324-owned-scalar-lut/late.bmp": 94,
}


def require(condition, detail):
    if not condition:
        raise ValueError(detail)


def plan(own_hidden):
    marker = (("sse2-private-hidden-placement", "private fixture destroyed"),) if own_hidden else ()
    return ([(n, "native", m) for n, m in SSE2+marker+SCALAR] +
            [(n, "downstream", m) for n, m in PYTHON])


def confined_file(report, relative):
    path = report / relative
    require(path.resolve() == path and path.is_file(), f"missing or aliased evidence: {relative}")
    return path


def bounded(path, limit=1_048_576):
    with path.open("rb") as stream:
        result=stream.read(limit+1)
    require(len(result)<=limit, f"evidence exceeds bounded size: {path.name}")
    return result


def receipt(report, relative, digest, size=None):
    require(isinstance(digest, str) and re.fullmatch(r"[0-9a-f]{64}", digest) is not None,
            f"invalid recorded SHA for {relative}")
    data = bounded(confined_file(report, relative), size if size is not None else 1_048_576)
    require((size is None or len(data) == size) and hashlib.sha256(data).hexdigest() == digest,
            f"modified evidence: {relative}")
    return data


def load(report, name):
    path = report / name
    if not path.exists() and not path.is_symlink():
        return None
    raw=bounded(confined_file(report, name))
    return json.loads(raw.decode("utf-8-sig")), hashlib.sha256(raw).hexdigest()


def latest_checkpoint(report):
    folder=report / "host-capture-journal"
    if folder.exists() or folder.is_symlink():
        require(folder.resolve()==folder and folder.is_dir(), "invalid checkpoint generation directory")
        names=sorted(p.name for p in folder.iterdir() if re.fullmatch(r"[0-9]{4}[.]json",p.name))
        if not names:
            return None
        require(len(names)<=256 and names==[f"{i:04d}.json" for i in range(1,len(names)+1)],
                "checkpoint generation numbering is not contiguous")
        relative="host-capture-journal/"+names[-1]
        loaded=load(report,relative)
        require(loaded is not None and isinstance(loaded[0],dict) and loaded[0].get("journal_version")==2 and
                type(loaded[0].get("generation")) is int and loaded[0]["generation"]==len(names),
                "checkpoint generation number or version differs")
        return (*loaded,relative)
    legacy=load(report,"host-capture-progress.json")
    return None if legacy is None else (*legacy,"host-capture-progress.json")


def audit(report, data, final, notes):
    require(isinstance(data, dict) and type(data.get("journal_version", 0)) is int and
            data.get("journal_version", 0) in (0, 1, 2), "unsupported evidence version")
    require(final or data.get("journal_version") in (1, 2), "unsupported journal version")
    require(type(data["owned_hidden_placement_requested"]) is bool, "invalid hidden-fixture setting")
    expected = plan(data["owned_hidden_placement_requested"])
    statuses = ("passed", "failed") if final else ("running", "failed", "passed")
    require(data["status"] in statuses, "invalid result/journal overall state")
    probes = data["probes"]
    require(isinstance(probes, list) and len(probes) <= len(expected), "invalid number of probes")
    counts = dict(native=0, downstream=0)
    unresolved = None
    for i, probe in enumerate(probes):
        name, kind, marker = expected[i]
        require(probe["name"] == name and probe["kind"] == kind and probe["log"] == name+".log",
                f"probe differs from the known order at position {i+1}")
        if probe["status"] == "passed":
            require(type(probe["exit_code"]) is int and probe["exit_code"] == 0,
                    f"nonzero or missing actual exit: {name}")
            if kind=="native":
                relative=probe["executable"]
                require(isinstance(relative,str) and relative.startswith(".build/reports/") and
                        not any(x in ("", ".", "..") for x in relative.split("/")) and relative.endswith(".exe") and
                        isinstance(probe["exe_sha256"],str) and re.fullmatch(r"[0-9a-f]{64}",probe["exe_sha256"]),
                        f"invalid recorded executable identity: {name}")
            raw = receipt(report, name+".log", probe["log_sha256"])
            require(marker.encode("ascii") in raw, f"missing known result text: {name}")
            counts[kind] += 1
        else:
            require(i==len(probes)-1 and probe["status"] in ("running", "timeout", "failed"),
                    "unresolved probe was not last")
            if "log_sha256" in probe:
                receipt(report, name+".log", probe["log_sha256"])
            unresolved = {"name": name, "recorded_status": probe["status"]}
    for kind, key in (("native", "native_count"), ("downstream", "downstream_python_count")):
        require(type(data[key]) is int and data[key] == counts[kind], f"inconsistent recorded {kind} count")
    seen = {"verified_native_logs": counts["native"], "verified_downstream_logs": counts["downstream"],
            "planned": len(expected), "unresolved": unresolved}
    if not final:
        # Even a journal with all logs verified is not a durable final pass.
        return 2, {"state": "incomplete", "notes": notes, **seen}
    if data["status"] == "failed":
        require(unresolved is None or unresolved["recorded_status"]!="running",
                "final failure still marks a probe running")
        return 1, {"state": "recorded_failure", **seen}
    require(unresolved is None and len(probes)==len(expected),
            "final success lacks a full verified probe set")
    files = data["artifacts"]
    require(isinstance(files, dict) and set(files)==set(ARTIFACTS), "unexpected final artifact set")
    for relative, count in ARTIFACTS.items():
        record=files[relative]
        require(type(record["bytes"]) is int and record["bytes"]==count, f"unexpected recorded size: {relative}")
        receipt(report, relative, record["sha256"], count)
    require(len({files[n]["sha256"] for n in ARTIFACTS if ARTIFACTS[n]==94})==1, "RGB10 artifact receipts differ")
    faults=report/"s323-author-faults"
    require(faults.resolve()==faults and faults.is_dir() and not any(faults.iterdir()),
            "incomplete-file fixture was missing or has a residual file")
    return 0, {"state": "verified_archive", "verified_artifacts": len(ARTIFACTS), **seen}


def inspect_report(path):
    try:
        reports=(ROOT/".build"/"reports").resolve()
        report=path.resolve()
        require(reports.is_relative_to(ROOT) and report.is_relative_to(reports) and report!=reports and
                report==path.absolute() and report.is_dir(), "expected a known report directory inside this workspace")
        final_bad=False
        try:
            final=load(report,"host-capture-result.json")
        except (json.JSONDecodeError, UnicodeError):
            final=None
            final_bad=True
        if final is not None:
            require(isinstance(final[0],dict), "invalid final report object")
            if final[0].get("journal_version") in (1,2):
                terminal=latest_checkpoint(report)
                if terminal is None:
                    return 2, {"state":"incomplete","notes":["final report has no terminal checkpoint"]}
                require(isinstance(terminal[0],dict), "invalid terminal checkpoint object")
                if terminal[0].get("status")=="running":
                    result=audit(report,terminal[0],False,["final report was not committed by the terminal checkpoint"])
                    if latest_checkpoint(report)!=terminal:
                        return 2, {"state":"incomplete","notes":["checkpoint changed during read"]}
                    return result
                committed=dict(terminal[0])
                if final[0].get("journal_version")==2:
                    require(type(final[0].get("terminal_generation")) is int and
                            committed.pop("generation",None)==final[0]["terminal_generation"],
                            "terminal generation does not match the final report")
                require(committed.pop("final_sha256",None)==final[1] and committed==final[0],
                        "terminal checkpoint does not match the final report")
            else:
                terminal=None
            result=audit(report, final[0], True, [])
            if load(report,"host-capture-result.json")!=final or (
                    terminal is not None and latest_checkpoint(report)!=terminal):
                return 2, {"state":"incomplete","notes":["final report or checkpoint changed during read"]}
            return result
        journal=latest_checkpoint(report)
        notes=["no verifiable final result; running steps are not counted as completed"]
        if final_bad:
            notes.append("final JSON is unreadable; only the journal prefix can be verified")
        if journal is None:
            require(not final_bad, "unreadable final result and no written journal")
            return 2, {"state": "incomplete", "notes": notes+["no machine-readable journal"],
                       "verified_native_logs": 0, "verified_downstream_logs": 0,
                       "planned": None, "unresolved": None}
        result=audit(report,journal[0],False,notes)
        if latest_checkpoint(report)!=journal:
            return 2, {"state":"incomplete","notes":["journal changed during read"]}
        return result
    except (OSError, ValueError, TypeError, KeyError, RecursionError) as problem:
        return 1, {"state": "invalid_evidence", "error": str(problem)}


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("report",type=Path)
    args=parser.parse_args()
    code,result=inspect_report(args.report)
    print(json.dumps(result,ensure_ascii=True,sort_keys=True))
    return code


if __name__=="__main__":
    sys.exit(main())
