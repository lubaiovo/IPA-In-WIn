#!/usr/bin/env python3
"""Check the complete stdout of the fixed frame-summary origin fixture."""
import argparse
import difflib
from pathlib import Path
import sys

from verify_frame_summary_timestamps import diagnostic, first, row

UI, METAL = "UIWindow", "CAMetalLayer"
HI, LO = (1 << 63) - 1, -(1 << 63)


def golden(old):
    clean = [
        first(UI, 0, 0), first(METAL, 0, 4),
        row(UI, 1000, 1015, 1, 7, 7, 7, 7, 0, 0, METAL, 7),
        row(METAL, 1000, 1015, 2, 0, 8, 8, 8, 0, 0, UI, 12),
    ]
    mixed = [
        first(METAL, -1, 41), first(UI, 0, -1),
        row(UI, 999, 1015, 2, 0, 1, 1, 1, 0, 0, METAL, -1),
        row(METAL, 999, 1015, 3, 5, 10, 10, 10, 0, 0, METAL, -2),
        diagnostic(3, 0),
    ] if old else [*clean, diagnostic(1, 4)]
    full = [
        first(UI, 0, 0), first(METAL, HI, HI),
        row(METAL, 0, HI, 1, HI, HI, HI, HI, 1, 1, UI, HI),
        row(UI, HI, HI, 2 if old else 1, 0, 0, 0, 0, 0, 0, METAL, LO if old else 1),
        diagnostic(1, 0) if old else diagnostic(0, 2),
    ]
    return [
        "[fixture] clean-origin", *clean,
        "[fixture] mixed-origin", *mixed,
        "[fixture] full-clock-range", *full,
    ]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("--baseline", action="store_true", help="require the known pre-fix behavior")
    args = parser.parse_args()
    actual = args.log.read_text(encoding="utf-8-sig").splitlines()
    expected = golden(args.baseline)
    if actual != expected:
        print("\n".join(difflib.unified_diff(expected, actual, fromfile="expected", tofile=args.log.name, lineterm="")),
              file=sys.stderr)
        return 1
    if args.baseline:
        print("frame-summary-origin: baseline=1 prelaunch_minus_1=1 negative_work=1 dropped_valid_gap=1")
    else:
        print("frame-summary-origin: exact=3 timing_invalid=6 stale=1 clean_mixed_equal=1 full_int64_range=1")
    return 0


if __name__ == "__main__":
    sys.exit(main())
