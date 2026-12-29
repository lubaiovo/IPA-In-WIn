#!/usr/bin/env python3
"""Verify the complete stdout of the synthetic frame-summary timestamps probe."""
import argparse
import difflib
from pathlib import Path
import sys


def first(source, start, work):
    return f"[frame-first] source={source} runner_start_to_accept_us={start} present_work_us={work}"


def row(source, start, end, count, p50, p95, p99, maximum, over50, over100, previous, work):
    return (
        f"[frame-summary] source={source} window_start_qpc_us={start} "
        f"window_end_qpc_us={end} intervals={count} p50_us={p50} p95_us={p95} "
        f"p99_us={p99} max_us={maximum} over50ms={over50} over100ms={over100} "
        f"max_previous_source={previous} max_present_work_us={work}"
    )


def diagnostic(stale, invalid):
    return f"[frame-summary-diagnostics] discarded_stale={stale} discarded_invalid_timestamp={invalid}"


def golden():
    ui, metal = "UIWindow", "CAMetalLayer"
    clean = [
        first(ui, 900, 11), first(metal, 1000, 13),
        row(ui, 1000, 1120, 2, 0, 20, 20, 20, 0, 0, metal, 17),
        row(metal, 1000, 1120, 1, 100, 100, 100, 100, 0, 0, ui, 13),
    ]
    return [
        "[fixture] zero", first(ui, 0, 4), first(metal, 0, 7),
        row(ui, 0, 300012, 3, 50000, 50001, 50001, 50001, 1, 0, metal, 31),
        row(metal, 0, 300012, 3, 100000, 100001, 100001, 100001, 2, 1, ui, 29),
        "[fixture] clean", *clean, "[fixture] stale", *clean, diagnostic(2, 2),
        "[fixture] exact-five-seconds", first(ui, 0, 2), first(metal, 4999999, 3),
        row(ui, 100, 5000100, 1, 1, 1, 1, 1, 0, 0, metal, 7),
        row(metal, 100, 5000100, 1, 4999999, 4999999, 4999999, 4999999, 1, 1, ui, 3),
        row(metal, 5000100, 5000101, 1, 1, 1, 1, 1, 0, 0, ui, 4),
        "[fixture] capacity-two-sources", first(ui, 0, 1), first(metal, 1, 2),
        row(ui, 10, 524811, 1024, 512, 973, 1014, 1024, 0, 0, ui, 1124),
        row(metal, 10, 524811, 1, 1, 1, 1, 1, 0, 0, ui, 2),
        row(metal, 524811, 524828, 1, 17, 17, 17, 17, 0, 0, ui, 201),
        "[fixture] no-accepted", diagnostic(0, 1),
    ]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path, help="stdout captured from the owned C++ fixture (UTF-8)")
    path = parser.parse_args().log
    actual = path.read_text(encoding="utf-8-sig").splitlines()
    expected = golden()
    if actual != expected:
        print("\n".join(difflib.unified_diff(expected, actual, fromfile="expected", tofile=path.name, lineterm="")),
              file=sys.stderr)
        return 1
    print("frame-summary-timestamps-cpu: exact=6 zero=1 equal=1 stale=2 invalid=3 thresholds=2 cap=1024 diagnostics=2")
    return 0


if __name__ == "__main__":
    sys.exit(main())
