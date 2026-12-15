"""Relate a hidden drag's host input submissions to DXGI acceptance (QPC).
Presentation times do not measure changed content or display scanout.
"""
from bisect import bisect_left
from collections import Counter
import re


def summarize_metal_intervals(guest_log, gaps):
    """Intersect sampled Metal call phases with absolute QPC presentation gaps.

    Operations can overlap or release their mutex internally. Union coverage
    is wall time with a sampled operation in progress, never GPU busy time.
    """
    names = ("entry_us", "order_us", "lock_us", "ready_us", "end_us")
    phases = ("present_mutex_wait", "metal_mutex_wait", "previous_frame_completion", "operation")
    records = []
    legacy = 0
    for line in guest_log.splitlines():
        if not line.startswith("[metal-lock] "):
            continue
        fields = {key: int(value) for key, value in re.findall(r"(\w+)=(-?\d+)", line)}
        if not all(key in fields for key in names):
            if any(key in fields for key in names):
                raise ValueError("Incomplete Metal call phases")
            legacy += 1
            continue
        points = [fields[key] for key in names]
        if any(a > b for a, b in zip(points, points[1:])):
            raise ValueError("Non-monotonic Metal call phases")
        records.append(fields)

    def union(intervals):
        total = 0
        end = None
        for left, right in sorted(intervals):
            total += right - max(left, end if end is not None else left) if end is None or right > end else 0
            end = max(right, end if end is not None else right)
        return total

    result = {"sampled_calls": len(records), "legacy_calls_without_clock": legacy,
              "threshold_us": 1000, "gaps": []}
    for gap in gaps:
        left, right = gap["qpc_us"]
        if left >= right:
            raise ValueError("Invalid presentation gap")
        spans = {phase: [] for phase in phases}
        calls = []
        all_spans = []
        for fields in records:
            start, end = max(left, fields["entry_us"]), min(right, fields["end_us"])
            if start >= end:
                continue
            all_spans.append((start, end))
            points = [fields[key] for key in names]
            overlap = {}
            for phase, a, b in zip(phases, points, points[1:]):
                a, b = max(left, a), min(right, b)
                overlap[phase] = max(0, b-a)
                if a < b:
                    spans[phase].append((a, b))
            calls.append({**fields, "overlap_us": end-start, "phase_overlap_us": overlap})
        covered = union(all_spans)
        result["gaps"].append({
            "frames": gap["frames"], "qpc_us": [left, right], "gap_us": right-left,
            "sampled_call_union_us": covered, "outside_sampled_calls_us": right-left-covered,
            "phase_union_us": {phase: union(value) for phase, value in spans.items()},
            "calls": sorted(calls, key=lambda value: value["overlap_us"], reverse=True),
        })
    return result


def summarize_drag(rows, posts, start, end, guest_log, *, busy, hardware, live):
    """Use only consecutive presentations inside the measured input window."""
    if len(rows) < 2 or not posts or not start <= posts[0] <= posts[-1] <= end:
        raise ValueError("Missing drag sample or invalid QPC window")
    if any(a > b for a, b in zip(posts, posts[1:])):
        raise ValueError("Non-monotonic input clock")
    stamps = [int(row["dxgi_present_us"]) for row in rows]
    if not start <= stamps[0] <= stamps[-1] <= end:
        raise ValueError("Presentation outside drag window")
    gaps = [right - left for left, right in zip(stamps, stamps[1:])]
    if min(gaps) < 0:
        raise ValueError("Non-monotonic DXGI acceptance clock")
    ordered = sorted(gaps)

    def percentile(p):
        # Same nearest-rank rule as native/src/frame_summary.h.
        return ordered[(len(ordered) * p + 99) // 100 - 1]

    def detail(i):
        a, b = rows[i], rows[i+1]
        left, right = stamps[i:i+2]
        first, last = bisect_left(posts, left), bisect_left(posts, right)
        inputs = [left, *posts[first:last], right]
        work = [int(r["host_work_us"]) for r in (a, b)]
        # Each acceptance lies within its own timed host span (bridge.cpp
        # record_frame and D3D12Surface::finish). Subtract both spans plus
        # 3 us of possible rounding. Other timing counters may overlap.
        return {
            "frames": [int(a["frame"]), int(b["frame"])],
            "sources": [a["source"], b["source"]],
            "qpc_us": [left, right], "gap_us": right-left,
            "posts": last-first,
            "max_post_gap_including_edges_us": max(y-x for x, y in zip(inputs, inputs[1:])),
            "host_work_us": work,
            "outside_adjacent_present_spans_min_us": max(0, right-left-sum(work)-3),
            "next_compile_us": int(b["compile_us"]),
            "next_captured": bool(int(b["captured"])),
        }

    touch = re.search(r"drag moves=(\d+) max_ms=([\d.]+) delay_ms=([\d.]+)", guest_log)
    if not touch:
        raise ValueError("No guest drag timing in log")
    return {
        "mode": "busy" if busy else "live" if live else "static",
        "adapter_request": "default" if hardware else "warp",
        "qpc_us": [start, end],
        "posted_move_qpc_us": posts,
        "guest": {"move_callbacks": int(touch[1]), "max_callback_gap_ms": float(touch[2]),
                  "max_touch_timestamp_to_handler_ms": float(touch[3])},
        "presentations_by_source": dict(Counter(row["source"] for row in rows)),
        "edge_gaps_us": [stamps[0]-start, end-stamps[-1]],
        "intervals": len(gaps),
        "nearest_rank_us": {f"p{p}": percentile(p) for p in (50, 95, 99)},
        "over50ms": sum(g > 50000 for g in gaps),
        "over100ms": sum(g > 100000 for g in gaps),
        "max_interval": detail(gaps.index(max(gaps))),
        "long_intervals": [detail(i) for i, gap in enumerate(gaps) if gap > 50000],
    }
