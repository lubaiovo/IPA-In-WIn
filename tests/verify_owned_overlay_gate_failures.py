#!/usr/bin/env python3
"""Inject ordinary subprocess/write outcomes at the gate's CPU boundary."""
from contextlib import ExitStack, redirect_stderr
from io import StringIO
import json
from pathlib import Path
import subprocess
import sys
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts" / "dev"))
import verify_owned_overlay_cpu as gate

def check(truth, note):
    if not truth:
        raise RuntimeError(note)

def exercise(archive, where):
    check(gate.inspect(archive)[1]["verified"] == 8, "baseline archive not verified")
    inv = json.loads((archive / "inventory.json").read_bytes())
    imports = [(archive / (r + ".imports.log")).read_bytes() for r, _, _ in gate.PLAN]
    graph = (archive / "target-graph.log").read_bytes()
    build = ROOT / inv["build"]
    approved = [(ROOT / item["program"]).resolve() for item in inv["inputs"]]
    expected = [("\n".join(lines) + "\n").encode("ascii") for _, _, lines in gate.PLAN]
    native_digest, native_write, native_boundary = gate.file_digest, gate.atomic_new, gate.confined
    statuses = {}
    cuts = {"publish-start": "0003.json", "publish-receipt": "0004.json",
            "publish-terminal": "0005.json", "publish-log": "bitmap.stderr.log"}
    for mode in ("nonzero", "errout", "missing-line", "timeout", "spawn-error",
                 "changed-before", "changed-after", "changed-path", *cuts):
        calls = []
        second_checks = 0
        def preflight(path, suite):
            check(path == build and suite is gate.OVERLAY, "preflight changed build")
            return inv, imports, graph
        def fake(argv, deadline):
            key = len(calls)
            check(key < 2 and argv == [str(approved[key])] and deadline == 45, "unexpected fixture launch")
            calls.append((key, approved[key].name))
            if key == 1 and mode == "timeout":
                raise subprocess.TimeoutExpired(argv, deadline, output=b"partial output", stderr=b"partial stderr")
            if key == 1 and mode == "spawn-error":
                raise OSError("synthetic spawn failure")
            code = 7 if key == 1 and mode in ("nonzero","publish-terminal") else 0
            raw = b"" if key == 1 and mode == "missing-line" else expected[key]
            err = b"synthetic stderr\n" if key == 1 and mode == "errout" else b""
            return subprocess.CompletedProcess(argv, code, raw, err)
        def hash_stub(path):
            nonlocal second_checks
            if path == approved[1]:
                second_checks += 1
                if (mode == "changed-before" and second_checks == 1 or
                        mode == "changed-after" and second_checks == 2):
                    return "0"*64
            return native_digest(path)
        def boundary(path, parent):
            if mode=="changed-path" and path == approved[1]:
                raise ValueError("synthetic late probe path alias")
            return native_boundary(path,parent)
        def fail_commit(path, raw):
            if path.name == cuts.get(mode):
                raise OSError("synthetic receipt publication failure")
            native_write(path, raw)
        out = where / mode
        with ExitStack() as stack:
            stack.enter_context(patch.object(gate, "prepare", side_effect=preflight))
            stack.enter_context(patch.object(gate, "run_child", side_effect=fake))
            stack.enter_context(patch.object(gate, "file_digest", side_effect=hash_stub))
            stack.enter_context(patch.object(gate, "atomic_new", side_effect=fail_commit))
            stack.enter_context(patch.object(gate, "confined", side_effect=boundary))
            if mode in cuts:
                with patch.object(sys,"argv",["verify_owned_overlay_cpu","run",str(build),str(out)]), redirect_stderr(StringIO()) as err:
                    rc=gate.main()
                data=json.loads(err.getvalue())
                check(rc==2 and data["state"]=="incomplete" and not data["terminal"] and data["verified"]==1
                      and data["error"]=="synthetic receipt publication failure","CLI did not report incomplete publication")
            else:
                check(gate.execute(build, out) == (1, "failed"), f"wrong failure state for {mode}")
        check(len(calls)==(1 if mode in ("changed-before","changed-path","publish-start") else 2),
              f"{mode} attempted a subsequent probe")
        code, state = gate.inspect(out)
        if mode in cuts:
            events={"publish-start":2,"publish-receipt":3,"publish-terminal":4,"publish-log":3}[mode]
            started="bitmap" if events==3 else None
            check(code==2 and state["state"]=="incomplete" and state["started"]==started and
                  state["events"]==events and state["verified"]==1 and not state["terminal"],"publication not incomplete")
            if events==3:
                check((out/"bitmap.stdout.log").read_bytes()==expected[1] and not (out/"events/0004.json").exists(),
                      "expected complete-looking but unpublished fixture output")
        else:
            check(code == 1 and state["state"] == "failed" and state["started"] is None
                  and state["events"] == 5 and state["verified"] == 1 and state["terminal"],f"{mode} report not terminal failure")
        if mode=="timeout":
            check((out/"bitmap.stdout.log").read_bytes()==b"partial output" and
                  (out/"bitmap.stderr.log").read_bytes()==b"partial stderr","timeout partial logs lost")
        if mode=="nonzero":
            check((out/"bitmap.stdout.log").read_bytes()==expected[1],"nonzero mock lacked full stdout")
        failed=(out/"events/0004.json")
        if failed.exists():
            entry=json.loads(failed.read_bytes())
            check(entry["exit_code"]==(7 if mode in ("nonzero","publish-terminal") else None if mode in (
                "timeout","spawn-error","changed-before","changed-path") else 0) and entry["error"],f"{mode} diagnostic receipt")
        statuses[mode]=state["state"]
    return statuses


def metadata(archive, where):
    sample = where/"tiny.txt"
    sample.write_bytes(b"owned gate metadata")
    check(gate.raw_receipt(where,"tiny.txt")==b"owned gate metadata","unbound base read")
    try:
        gate.raw_receipt(where,"tiny.txt",None)
    except ValueError:
        pass
    else:
        raise RuntimeError("empty expected digest bypassed receipt validation")

    # Fake ordinary CMake metadata from the approved stage, no compiler children.
    model = where/"missing-ninja-input"
    model.mkdir()
    previous=json.loads((archive/"inventory.json").read_bytes())
    src=ROOT/previous["build"]
    lines=(src/"CMakeCache.txt").read_text("utf-8-sig").splitlines()
    (model/"CMakeCache.txt").write_text("\n".join(x for x in lines if not x.startswith("CMAKE_MAKE_PROGRAM:")),encoding="utf-8")
    (model/"build.ninja").write_text("build all: phony\n",encoding="utf-8")
    with patch.object(gate,"run_child",side_effect=AssertionError("metadata control must not launch tool")):
        try:
            gate.prepare(model)
        except ValueError as err:
            check(str(err)=="expected exactly one CMake Ninja tool path","wrong diagnostic for missing Ninja path")
        else:
            raise RuntimeError("missing Ninja metadata accepted")


def main():
    try:
        check(len(sys.argv)==3,"expected passed overlay run and fresh output folder")
        archive, where=(gate.confined(Path(x),gate.reports_dir()) for x in sys.argv[1:])
        check(not where.exists() and not where.is_relative_to(archive),"expected separate new region")
        where.mkdir()
        statuses=exercise(archive,where)
        metadata(archive,where)
        print(f"owned-overlay failures: terminal_failed={sum(x=='failed' for x in statuses.values())} incomplete={sum(x=='incomplete' for x in statuses.values())} metadata_rejected=2 later_fixture_attempts=0 native_replays=0")
        return 0
    except (OSError,ValueError,RuntimeError,KeyError) as err:
        print(f"owned-overlay failure tests: {err}",file=sys.stderr)
        return 1


if __name__=="__main__":
    sys.exit(main())
