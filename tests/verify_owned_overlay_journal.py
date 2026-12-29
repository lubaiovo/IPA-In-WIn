#!/usr/bin/env python3
"""Inspect isolated copies of one owned overlay report; no probes launched."""
import json
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts" / "dev"))
from verify_owned_overlay_cpu import PLAN, confined, inspect, reports_dir


def try_inspecting(p):
    try:
        return inspect(p)
    except (OSError, ValueError, KeyError, TypeError) as error:
        return 1, dict(state="invalid", detail=str(error))


def require(value, why):
    if not value:
        raise ValueError(why)


def clone(src, out, event_set, change=None):
    out.mkdir()
    (out / "events").mkdir()
    allowed = ["inventory.json","target-graph.log"]
    for role, _, _ in PLAN:
        allowed.extend(f"{role}.{k}.log" for k in ("imports", "stdout", "stderr"))
    allowed.extend(f"events/{i:04d}.json" for i in event_set)
    for name in allowed:
        t = (src / name).read_bytes()
        if change and name == change[0]:
            t = change[1](t)
        with (out / name).open("xb") as f:
            f.write(t)


def main():
    try:
        require(len(sys.argv) == 3, "supply owned completed gate and new negative test directory")
        root = reports_dir()
        src, out = (confined(Path(x), root) for x in sys.argv[1:])
        require(not out.exists() and not out.is_relative_to(src), "expected fresh independent negative folder")
        code, r = try_inspecting(src)
        require(code == 0 and r["verified"] == 8 and r["events"] == 17, "positive fixture archive")
        out.mkdir()
        cases = (
            ("empty", (), None, 2, 0),
            ("interrupted-with-log", (1,2,3), None, 2, 1),
            ("all-without-terminal", range(1,17), None, 2, 8),
            ("missing-interior", (1,3), None, 1, None),
            ("wrong-stdout", range(1,18), ("srv.stdout.log", lambda x:x+b"\nchanged\n"), 1, None),
            ("wrong-import", range(1,18), ("copy.imports.log", lambda x:x+b"\n    USER32.dll\n"), 1, None),
            ("wrong-role-path", range(1,18), ("inventory.json", lambda x:x.replace(b"overlay-srv-table-cpu-probe",b"other-test-cpu-probe",1)),1,None),
            ("unbound-terminal", range(1,18), ("events/0017.json", lambda x:x.replace(b'"verified": 8',b'"verified": 7',1)),1,None),
        )
        for name, events, change, expected_code, passes in cases:
            clone(src,out/name,events,change)
            code, found = try_inspecting(out/name)
            require(code == expected_code and (passes is None or found["verified"] == passes),f"{name}: {found}")
        print("owned-overlay inspector: positive=1 incomplete=3 rejected=5 tests_replayed=0")
        return 0
    except (OSError,ValueError,KeyError,TypeError) as error:
        print(json.dumps(dict(error=str(error)),ensure_ascii=True),file=sys.stderr)
        return 1


if __name__=="__main__":
    sys.exit(main())
