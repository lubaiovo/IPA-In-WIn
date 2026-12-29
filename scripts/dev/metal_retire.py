"""Join host encode/fence and guest Metal callback samples by task and ticket.

Set IPA_METAL_RETIRE_TRACE=1 in the runner environment and pass
--diag-env IPA_METAL_RETIRE_TRACE=1 for the client of --client-app or
--exec-env IPA_METAL_RETIRE_TRACE=1 for a standalone guest.
Use a separate invocation per run. A timed stop can leave incomplete tickets.
Intervals overlap and are not frame times.
"""
import argparse
from collections import Counter
import json
import math
from pathlib import Path
import re
import statistics

LINE = re.compile(r"\[metal-(encode|retire|callback)\]\s+(.*)")
FIELDS = {
    "encode": ("draws", "pages", "reused", "upload_bytes", "encode_us", "surface_us", "submit_us"),
    "retire": ("surfaces", "downloads", "gpu_us", "wait_us", "surface_us", "tail_us"),
    "callback": ("handlers", "schedule_us", "retire_us", "dispatch_us", "handlers_us"),
}


def analyze(lines, *, pid=None, draws=None, surfaces=None, callbacks=False):
    rows = {}
    for number, line in enumerate(lines, 1):
        match = LINE.search(line)
        if not match:
            continue
        kind, text = match.groups()
        parts = re.findall(r"(\w+)=(-?\d+)", text)
        values = {k: int(v) for k, v in parts}
        if len(parts) != len(values) or set(values) != {"pid", "ticket", *FIELDS[kind]}:
            raise ValueError(f"malformed {kind} at line {number}")
        key = values.pop("pid"), values.pop("ticket")
        if pid is not None and key[0] != pid:
            continue
        row = rows.setdefault(key, {})
        if kind in row:
            raise ValueError(f"duplicate {kind} for {key} at line {number}")
        row[kind] = values

    selected = []
    skipped = Counter()
    for key, row in rows.items():
        if "retire" not in row or (callbacks and "callback" not in row):
            skipped["incomplete"] += 1
        elif surfaces is not None and row["retire"]["surfaces"] != surfaces:
            skipped["other_surface_count"] += 1
        elif draws is not None and row.get("encode", {}).get("draws") != draws:
            skipped["other_or_missing_draw_count"] += 1
        else:
            selected.append(row)
    stats = {}
    for kind, fields in FIELDS.items():
        for field in fields:
            v = sorted(row[kind][field] for row in selected if kind in row)
            if v:
                stats[f"{kind}.{field}"] = {"n": len(v), "p50": statistics.median(v),
                                          "p95": v[math.ceil(.95 * len(v)) - 1],
                                          "p99": v[math.ceil(.99 * len(v)) - 1], "max": v[-1]}
    return {"tickets": len(rows), "selected": len(selected), "skipped": dict(skipped), "stats": stats}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("--pid", type=int)
    parser.add_argument("--draws", type=int)
    parser.add_argument("--surfaces", type=int)
    parser.add_argument("--callbacks", action="store_true", help="require the guest callback record too")
    args = parser.parse_args()
    with args.log.open(encoding="utf-8-sig", errors="replace") as f:
        result = analyze(f, pid=args.pid, draws=args.draws, surfaces=args.surfaces, callbacks=args.callbacks)
    print(json.dumps(result, indent=2))
    raise SystemExit(0 if result["selected"] else 1)
