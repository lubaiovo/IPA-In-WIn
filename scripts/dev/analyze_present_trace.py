"""Read complete Phase 85 pointer-stage logs and report inclusive wall time.

No guest, build, or external packages are used. Missing/invalid trace data never
produces measured frame statistics. Run with one or more log paths, optionally
--output PATH. Exit 1 means at least one log failed validation.
"""

from __future__ import annotations

import argparse
from collections import Counter, defaultdict
from dataclasses import dataclass, field
import json
from pathlib import Path
import re
from typing import Any


STAGES = {
    16: "frame", 18: "frame_prepare", 20: "plane_prepare",
    22: "plane_bitmap", 24: "plane_publish", 26: "fallback_draw",
    28: "fallback_publish", 30: "direct_publish",
}
OUTCOMES = {
    0: "Interrupted", 1: "Complete", 2: "Accepted", 3: "Declined",
    4: "Submitted", 5: "NoWindows", 6: "NoOverlay", 7: "Unchanged",
    8: "InvalidDimensions", 9: "AllocationFailed", 10: "Unsupported",
    11: "DirectAccepted", 12: "PlanesAccepted", 13: "FallbackSubmitted",
}
SUMMARY_FIELDS = {
    "written", "capacity", "retained", "overwritten", "window",
    "omitted_retained", "ticks_per_second",
}
RECORD_FIELDS = {
    "seq", "tick", "pid", "version", "pthread", "stage", "packet", "phase", "depth",
}
KEY_VALUE = re.compile(r"([a-z_]+)=((?:0x[0-9a-fA-F]+)|(?:[0-9]+))\Z")


class AnalysisError(ValueError):
    def __init__(self, code: str, message: str, line: int | None = None):
        self.code, self.line = code, line
        super().__init__(message)

    def as_dict(self) -> dict[str, Any]:
        return {"code": self.code, "line": self.line, "message": str(self)}


@dataclass(frozen=True)
class Record:
    seq: int
    tick: int
    pid: int
    version: int
    pthread: int
    stage: int
    packet: int
    phase: int
    depth: int
    line: int

    @property
    def thread(self) -> tuple[int, int, int]:
        return self.pid, self.version, self.pthread

    @property
    def identity(self) -> tuple[int, int, int, int]:
        return *self.thread, self.packet


@dataclass
class Frame:
    start: Record
    end: Record | None = None
    segments: list[tuple[Record, Record]] = field(default_factory=list)
    nested: list["Frame"] = field(default_factory=list)


@dataclass
class OpenScope:
    start: Record
    frame: Frame


def parse_fields(tail: str, expected: set[str], line: int) -> dict[str, int]:
    fields = {}
    for token in tail.split():
        match = KEY_VALUE.fullmatch(token)
        if not match or match[1] in fields:
            raise AnalysisError("malformed_trace", f"Invalid or repeated field {token!r}", line)
        number = int(match[2], 16 if match[2].startswith("0x") else 10)
        if number > 0xFFFFFFFFFFFFFFFF:
            raise AnalysisError("malformed_trace", "Field exceeds uint64", line)
        fields[match[1]] = number
    if fields.keys() != expected:
        raise AnalysisError("malformed_trace", f"Fields differ from expected {sorted(expected)}", line)
    return fields


def parse_log(text: str) -> tuple[dict[str, int] | None, list[Record]]:
    summaries, records = [], []
    for line_number, line in enumerate(text.splitlines(), 1):
        markers = re.findall(r"\[pointer-stages?\]", line)
        if not markers:
            continue
        if len(markers) != 1:
            raise AnalysisError("malformed_trace", "Multiple trace records on one line", line_number)
        marker = markers[0]
        # Other process output may precede a complete ASCII trace record.
        tail = line.split(marker, 1)[1].strip()
        if marker == "[pointer-stages]":
            summaries.append((parse_fields(tail, SUMMARY_FIELDS, line_number), line_number))
        else:
            record = parse_fields(tail, RECORD_FIELDS, line_number)
            if any(record[k] > 0xFFFFFFFF for k in ("pid", "version", "stage", "phase")):
                raise AnalysisError("malformed_trace", "Field exceeds uint32", line_number)
            records.append(Record(**record, line=line_number))
    if len(summaries) > 1:
        raise AnalysisError("multiple_summaries", "Expected one complete dump per input log")
    if not summaries:
        if records:
            raise AnalysisError("missing_summary", "Records exist without a dump summary")
        return None, []
    summary, summary_line = summaries[0]
    if summary["overwritten"] or summary["omitted_retained"]:
        raise AnalysisError("lost_records", "Summary reports overwritten or omitted records", summary_line)
    if not summary["capacity"] or not summary["ticks_per_second"]:
        raise AnalysisError("invalid_summary", "Capacity and tick frequency must be positive", summary_line)
    if (summary["retained"] != min(summary["written"], summary["capacity"])
            or summary["overwritten"] != summary["written"] - summary["retained"]
            or summary["window"] > summary["retained"]
            or summary["omitted_retained"] != summary["retained"] - summary["window"]):
        raise AnalysisError("invalid_summary", "Inconsistent summary counts", summary_line)
    if len(records) != summary["window"]:
        raise AnalysisError("record_count", "Record count differs from summary window", summary_line)
    if summary["written"] != len(records):
        raise AnalysisError("record_count", "Input does not contain every written record", summary_line)
    for expected_seq, record in enumerate(records):
        if record.seq != expected_seq:
            raise AnalysisError("sequence", f"Expected seq {expected_seq}, found {record.seq}", record.line)
    return summary, records


def pair_frames(records: list[Record]) -> list[Frame]:
    stacks: dict[tuple[int, int, int], list[OpenScope]] = defaultdict(list)
    seen_frames, frames = set(), []
    for record in records:
        if not 16 <= record.stage <= 31:
            continue
        if not record.packet:
            raise AnalysisError("zero_present_id", "New stage has a zero present ID", record.line)
        stack = stacks[record.thread]
        if record.stage % 2 == 0:
            if record.phase:
                raise AnalysisError("entry_outcome", "Entry outcome must be zero", record.line)
            active_frame = next((s.frame for s in reversed(stack) if s.start.stage == 16), None)
            if record.stage == 16:
                if record.identity in seen_frames:
                    raise AnalysisError("duplicate_frame", "Present identity was already entered", record.line)
                seen_frames.add(record.identity)
                frame = Frame(record)
                if active_frame:
                    active_frame.nested.append(frame)
                frames.append(frame)
            else:
                if active_frame is None:
                    raise AnalysisError("outside_frame", "Segment entered outside a frame", record.line)
                if active_frame.start.identity != record.identity:
                    raise AnalysisError("identity", "Segment identity differs from innermost frame", record.line)
                frame = active_frame
            stack.append(OpenScope(record, frame))
            continue
        if not stack:
            raise AnalysisError("unmatched_exit", "Exit has no open scope on this PID/version/thread", record.line)
        scope = stack[-1]
        if scope.start.identity != record.identity:
            raise AnalysisError("identity", "Exit identity differs from top scope", record.line)
        if scope.start.stage + 1 != record.stage:
            raise AnalysisError("scope_order", f"Expected stage {scope.start.stage + 1}, found {record.stage}", record.line)
        if record.tick < scope.start.tick:
            raise AnalysisError("negative_wall", "Exit tick precedes entry tick", record.line)
        stack.pop()
        if scope.start.stage == 16:
            scope.frame.end = record
        else:
            scope.frame.segments.append((scope.start, record))
    remaining = [scope for stack in stacks.values() for scope in stack]
    if remaining:
        first = min(remaining, key=lambda scope: scope.start.seq)
        raise AnalysisError("unmatched_entry", "End of log reached with open scopes", first.start.line)
    for frame in frames:
        assert frame.end is not None
        for start, end in frame.segments:
            if (not frame.start.seq < start.seq <= end.seq < frame.end.seq
                    or not frame.start.tick <= start.tick <= end.tick <= frame.end.tick):
                raise AnalysisError("containment", "Segment is not contained by its frame", start.line)
        for child in frame.nested:
            assert child.end is not None
            if (not frame.start.seq < child.start.seq < child.end.seq < frame.end.seq
                    or not frame.start.tick <= child.start.tick <= child.end.tick <= frame.end.tick):
                raise AnalysisError("containment", "Nested frame is not contained by its parent", child.start.line)
    return frames


def union_ticks(intervals: list[tuple[int, int]]) -> int:
    total, last_start, last_end = 0, None, None
    for start, end in sorted(intervals):
        if last_end is None or start > last_end:
            if last_end is not None:
                total += last_end - last_start
            last_start, last_end = start, end
        else:
            last_end = max(last_end, end)
    return total + (last_end - last_start if last_end is not None else 0)


def distribution(values: list[float]) -> dict[str, float | int | None]:
    ordered = sorted(values)
    def percentile(q: float) -> float | None:
        if not ordered:
            return None
        at = (len(ordered) - 1) * q
        lower = int(at)
        return ordered[lower] + (ordered[min(lower + 1, len(ordered) - 1)] - ordered[lower]) * (at - lower)
    return {
        "count": len(ordered), "sum_ms": sum(ordered),
        "min_ms": ordered[0] if ordered else None,
        "mean_ms": sum(ordered) / len(ordered) if ordered else None,
        "p50_ms": percentile(.50), "p90_ms": percentile(.90),
        "p95_ms": percentile(.95), "p99_ms": percentile(.99),
        "max_ms": ordered[-1] if ordered else None,
    }


def outcome_counts(values: list[int]) -> dict[str, dict[str, Any]]:
    return {str(value): {"name": OUTCOMES.get(value, "Unknown"), "count": count}
            for value, count in sorted(Counter(values).items())}


def analyze_text(text: str, source: str = "<memory>") -> dict[str, Any]:
    summary, records = parse_log(text)
    frames = pair_frames(records)
    result: dict[str, Any] = {
        "source": source, "validation_passed": True,
        "integrity": "complete" if summary is not None else "unverified_no_summary",
        "status": "measured" if frames else "no_present_stages" if summary else "no_trace",
        "measured": bool(frames), "summary": summary, "record_count": len(records),
        "new_stage_record_count": sum(16 <= r.stage <= 31 for r in records),
        "stage_counts": dict(sorted(Counter(str(r.stage) for r in records).items(), key=lambda p: int(p[0]))),
        "notes": [
            "All durations are inclusive wall time, not CPU or GPU execution time.",
            "Coverage uses the union of this present ID's non-frame segments, so overlap is counted once.",
            "Uncovered time includes uninstrumented work and may include nested frame time.",
            "Repeated segment invocations are retained and included in per-frame inclusive sums.",
            "PlanesAccepted means presentOverlayPlanes returned YES, including a statusless empty-items clear.",
            "Absent new stages do not establish that Phase 85 was enabled or exercised.",
            "Percentiles use linear interpolation between sorted samples.",
        ],
        "frame_count": len(frames), "frames": [], "groups": {},
    }
    if not frames:
        return result
    scale = 1000.0 / summary["ticks_per_second"]
    group_values, group_outcomes = defaultdict(list), defaultdict(list)
    frame_rows = result["frames"]
    for frame in frames:
        start, end = frame.start, frame.end
        intervals = [(a.tick, b.tick) for a, b in frame.segments]
        duration = end.tick - start.tick
        coverage = union_ticks(intervals)
        row = {
            "pid": start.pid, "version": start.version, "pthread": f"0x{start.pthread:x}",
            "present_id": start.packet, "entry_seq": start.seq, "exit_seq": end.seq,
            "entry_tick": start.tick, "exit_tick": end.tick,
            "outcome": end.phase, "outcome_name": OUTCOMES.get(end.phase, "Unknown"),
            "wall_ms": duration * scale, "covered_wall_ms": coverage * scale,
            "uncovered_wall_ms": (duration - coverage) * scale,
            "uncovered_fraction": (duration - coverage) / duration if duration else None,
            "nested_frame_count": len(frame.nested),
            "nested_frame_union_wall_ms": union_ticks([(f.start.tick, f.end.tick) for f in frame.nested]) * scale,
            "segments": [], "segment_inclusive_sum_ms": {},
        }
        group_values["frame"].append(duration * scale)
        group_outcomes["frame"].append(end.phase)
        per_frame = defaultdict(float)
        for segment_start, segment_end in sorted(frame.segments, key=lambda pair: pair[0].seq):
            group = STAGES[segment_start.stage]
            wall = (segment_end.tick - segment_start.tick) * scale
            group_values[group].append(wall)
            group_outcomes[group].append(segment_end.phase)
            per_frame[group] += wall
            row["segments"].append({
                "group": group, "entry_stage": segment_start.stage,
                "entry_seq": segment_start.seq, "exit_seq": segment_end.seq,
                "entry_tick": segment_start.tick, "exit_tick": segment_end.tick,
                "wall_ms": wall, "outcome": segment_end.phase,
                "outcome_name": OUTCOMES.get(segment_end.phase, "Unknown"),
            })
        row["segment_inclusive_sum_ms"] = dict(per_frame)
        frame_rows.append(row)
    for group in STAGES.values():
        result["groups"][group] = {
            "wall": distribution(group_values[group]),
            "outcomes": outcome_counts(group_outcomes[group]),
            "per_frame_inclusive_sum_wall": distribution([
                row["wall_ms"] if group == "frame" else row["segment_inclusive_sum_ms"].get(group, 0.0)
                for row in frame_rows]),
        }
    result["coverage"] = {
        "covered_wall": distribution([row["covered_wall_ms"] for row in frame_rows]),
        "uncovered_wall": distribution([row["uncovered_wall_ms"] for row in frame_rows]),
        "frame_wall_sum_ms": sum(row["wall_ms"] for row in frame_rows),
        "uncovered_wall_sum_ms": sum(row["uncovered_wall_ms"] for row in frame_rows),
    }
    return result


def analyze_path(path: Path) -> dict[str, Any]:
    try:
        # Replacement is limited to unrelated log text. Trace fields remain strict ASCII.
        return analyze_text(path.read_bytes().decode("utf-8", errors="replace"), str(path.resolve()))
    except (AnalysisError, OSError) as error:
        detail = error.as_dict() if isinstance(error, AnalysisError) else {"code": "io", "message": str(error)}
        return {"source": str(path.resolve()), "validation_passed": False, "measured": False,
                "status": "invalid", "errors": [detail]}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("logs", nargs="+", type=Path)
    parser.add_argument("--output", type=Path, help="Write the JSON report to this path")
    args = parser.parse_args()
    results = [analyze_path(path) for path in args.logs]
    output = json.dumps({"schema_version": 1, "logs": results}, ensure_ascii=False, indent=2) + "\n"
    if args.output:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(output, encoding="utf-8")
    else:
        print(output, end="")
    return 0 if all(result["validation_passed"] for result in results) else 1


if __name__ == "__main__":
    raise SystemExit(main())
