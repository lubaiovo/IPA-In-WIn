#!/usr/bin/env python3
"""Independent exact stdout oracle for the owned FrameSummary worker fixture."""
import argparse
from collections import Counter
from pathlib import Path

U, M = "UIWindow", "CAMetalLayer"


def first(source, lag, work):
    return f"[frame-first] source={source} runner_start_to_accept_us={lag} present_work_us={work}"


def summary(source, start, end, count, p50, p95, p99, peak, previous, work, over50=0, over100=0):
    return (
        f"[frame-summary] source={source} window_start_qpc_us={start} window_end_qpc_us={end} intervals={count}"
        f" p50_us={p50} p95_us={p95} p99_us={p99} max_us={peak} over50ms={over50} over100ms={over100}"
        f" max_previous_source={previous} max_present_work_us={work}"
    )


DEFERRED = (
    first(U, 1, 1), first(M, 30, 4),
    summary(U, 101, 150, 1, 20, 20, 20, 20, M, 6),
    summary(M, 101, 150, 1, 29, 29, 29, 29, U, 4),
    "[frame-summary-diagnostics] discarded_stale=1 discarded_invalid_timestamp=1",
)
TIE_UI = (
    first(U, 10, 2), first(M, 20, 11),
    summary(U, 10, 25, 1, 10, 10, 10, 10, U, 7),
    summary(M, 10, 25, 2, 0, 5, 5, 5, M, 13),
)
TIE_METAL = (
    first(U, 10, 2), first(M, 20, 11),
    summary(U, 10, 25, 1, 0, 0, 0, 0, M, 7),
    summary(M, 10, 25, 2, 5, 10, 10, 10, U, 11),
)
THRESHOLD_RECORD = (
    first(U, 100, 1), first(M, 5000100, 9),
    summary(U, 100, 5000100, 1, 100, 100, 100, 100, U, 2),
    summary(M, 100, 5000100, 1, 4999900, 4999900, 4999900, 4999900, U, 9, 1, 1),
)
THRESHOLD_FINISH = (
    first(U, 100, 1),
    summary(U, 100, 200, 1, 100, 100, 100, 100, U, 2),
)

FIXED = (
    ("deferred-and-close", DEFERRED),
    ("tie-ordered-ui", TIE_UI),
    ("tie-ordered-metal", TIE_METAL),
    ("threshold-ordered-record", THRESHOLD_RECORD),
    ("threshold-ordered-finish", THRESHOLD_FINISH),
)


def groups(text):
    out = []
    for line in text.splitlines():
        if line.startswith("[case ") and line.endswith("]"):
            out.append((line[6:-1], []))
        elif not out:
            raise ValueError(f"line preceding the first case: {line!r}")
        else:
            out[-1][1].append(line)
    return [(tag, tuple(lines)) for tag, lines in out]


def verify(text):
    blocks = groups(text)
    if blocks[:len(FIXED)] != list(FIXED):
        raise ValueError("a forced-order block differed from its independent exact oracle")
    seen = Counter()
    for i, (tag, lines) in enumerate(blocks[len(FIXED):]):
        if i % 2 == 0 and tag == "tie-race" and lines in (TIE_UI, TIE_METAL):
            seen["race_ui" if lines == TIE_UI else "race_metal"] += 1
        elif i % 2 == 1 and tag == "threshold-race" and lines in (THRESHOLD_RECORD, THRESHOLD_FINISH):
            seen["race_record" if lines == THRESHOLD_RECORD else "race_finish"] += 1
        else:
            raise ValueError(f"unexpected sequence or non-linearizable output in block {i+len(FIXED)+1}: {tag}")
    if seen["race_ui"] + seen["race_metal"] != 64 or seen["race_record"] + seen["race_finish"] != 64:
        raise ValueError("missing competing-order cases")
    return seen


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("owned_stdout", type=Path)
    counts = verify(parser.parse_args().owned_stdout.read_text("utf-8-sig"))
    print(f"frame-summary-concurrency: forced=5 tie_races=64 threshold_races=64 "
          f"tie_ui_first={counts['race_ui']} tie_metal_first={counts['race_metal']} "
          f"record_first={counts['race_record']} finish_first={counts['race_finish']} "
          "owned_threads=1 real_presents=0")


if __name__ == "__main__":
    main()
