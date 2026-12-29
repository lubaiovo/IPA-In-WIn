"""Separate launch jitter from work measured by the owned D3D12 cadence probe."""
import argparse
import csv
import io
import json
from pathlib import Path

from analyze_present_trace import distribution

RATE = 120
FRAMES = 120
TRIALS = 3
SIZES = ((640, 360), (1170, 2532))
COLUMNS = ("width", "height", "trial", "frame", "planned_us", "started_us", "bitmap_ready_us", "returned_us")
RENDER_PHASES = ("clear", "blend", "submit", "dxgi_and_ready_wait", "drain")


def at_frame(frame):
    return frame * 1_000_000 // RATE


def durations(series):
    return distribution([n / 1000 for n in series])


def trial_result(rows, phases=()):
    wake = [(started - planned) for planned, started, _, _ in rows]
    paint = [bitmap - started for _, started, bitmap, _ in rows]
    render = [returned - bitmap for _, _, bitmap, returned in rows]
    work = [returned - started for _, started, _, returned in rows]
    completed = [returned for _, _, _, returned in rows]
    over_work = 0
    deadline_misses = 0
    misses_under_work_budget = 0
    for i, (planned, _, _, done) in enumerate(rows):
        span = at_frame(i + 1) - planned
        misses = done > at_frame(i + 1)
        over_work += work[i] > span
        deadline_misses += misses
        misses_under_work_budget += misses and work[i] <= span
    result = {
        "frames": len(rows),
        "late_start_ms": durations(wake),
        "prepare_bitmap_ms": durations(paint),
        "render_and_wait_ms": durations(render),
        "total_frame_work_ms": durations(work),
        "return_intervals_ms": durations([b - a for a, b in zip(completed, completed[1:])]),
        "work_over_slot_budget": over_work,
        "returned_after_next_planned_slot": deadline_misses,
        "missed_next_slot_despite_work_in_budget": misses_under_work_budget,
        "tail_after_trial_ms": max(0, completed[-1] - at_frame(FRAMES)) / 1000,
    }
    if phases:
        result["render_phases_ms"] = {name: durations(values) for name, values in zip(RENDER_PHASES,zip(*phases))}
        # finish() has returned before the probe explicitly waits for the
        # final GPU fence. Neither boundary is a display scanout timestamp.
        finish = [returned - steps[-1] for (_, _, _, returned), steps in zip(rows, phases)]
        late_finish = sum(value > at_frame(i + 1) for i,value in enumerate(finish))
        buckets = dict.fromkeys(("wake","prepare_bitmap",*RENDER_PHASES),0)
        for i, ((_, started, bitmap, done), steps) in enumerate(zip(rows,phases)):
            next_slot = at_frame(i + 1)
            if done <= next_slot:
                continue
            if started > next_slot:
                buckets["wake"] += 1
            elif bitmap > next_slot:
                buckets["prepare_bitmap"] += 1
            else:
                boundary = bitmap
                for name, duration in zip(RENDER_PHASES,steps):
                    boundary += duration
                    if boundary > next_slot:
                        buckets[name] += 1
                        break
                else:
                    raise ValueError("elapsed frame misses its deadline but phase boundaries do not")
        if sum(buckets.values()) != deadline_misses or buckets["drain"] != deadline_misses - late_finish:
            raise ValueError("inconsistent cadence deadline attribution")
        result.update(
            work_through_dxgi_return_ms=durations([done - started for done, (_, started, _, _) in zip(finish,rows)]),
            dxgi_returned_after_next_planned_slot=late_finish,
            missed_only_during_final_drain=buckets["drain"],
            first_deadline_crossing=buckets,
        )
    return result


def parse_phases(log):
    modes = [line.removeprefix("cadence timer ") for line in log.splitlines() if line.startswith("cadence timer ")]
    if modes and (len(modes) != 1 or modes[0] not in ("std-sleep-until", "waitable-high-resolution")):
        raise ValueError("invalid cadence timer identity")
    timings = {}
    for line in log.splitlines():
        if not line.startswith("cadence stage "):
            continue
        numbers = [int(value) for value in line.removeprefix("cadence stage ").split(",")]
        if len(numbers) != 9:
            raise ValueError("invalid cadence phase row")
        key, values = tuple(numbers[:4]), numbers[4:]
        if key in timings or any(v < 0 for v in values):
            raise ValueError("duplicate or negative cadence phases")
        timings[key] = values
    if bool(modes) != bool(timings):
        raise ValueError("incomplete cadence phase trace")
    return modes[0] if modes else None, timings


def analyze_trace(data, captures):
    first, sep, records = data.partition("\n")
    if not sep or not first.startswith("adapter=") or not first[8:].strip():
        raise ValueError("missing adapter identity")
    reader = csv.DictReader(io.StringIO(records))
    if tuple(reader.fieldnames or ()) != COLUMNS:
        raise ValueError("invalid cadence columns")
    captured = [line for line in captures.splitlines() if line.startswith("cadence captured ")]
    expected = [f"cadence captured {w}x{h} trial {trial} verified"
                for w, h in SIZES for trial in range(1, TRIALS + 1)]
    if captured != expected:
        raise ValueError("missing or inconsistent end-of-trial pixel evidence")
    timer, phases = parse_phases(captures)
    trials = []
    for w, h in SIZES:
        for trial in range(1, TRIALS + 1):
            rows, row_phases = [], []
            for i in range(FRAMES):
                record = next(reader, None)
                if record is None or None in record or any(v is None for v in record.values()):
                    raise ValueError("missing or malformed cadence row")
                width, height, number, frame, planned, started, bitmap, returned = [
                    int(record[name]) for name in COLUMNS
                ]
                if (width, height, number, frame) != (w, h, trial, i) or planned != at_frame(i):
                    raise ValueError("unexpected frame order or requested cadence")
                if not planned <= started <= bitmap <= returned or (rows and started < rows[-1][-1]):
                    raise ValueError("nonmonotonic cadence clocks")
                rows.append((planned, started, bitmap, returned))
                if timer:
                    steps = phases.pop((w,h,trial,i), ())
                    if not steps or sum(steps) != returned - bitmap:
                        raise ValueError("missing or inconsistent cadence phases")
                    row_phases.append(steps)
            trials.append(dict(width=w, height=h, trial=trial, **trial_result(rows,row_phases)))
    if next(reader, None) is not None or phases:
        raise ValueError("unexpected cadence rows after end")
    return dict(adapter=first[8:].strip(), timer=timer, planned_hz=RATE, frames_per_trial=FRAMES,
                verified_final_pixels=len(captured), trials=trials,
                note="Host offscreen rendering and queue waits, not display scanout, iOS input, or app frame rates.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace", type=Path, help="probe stdout CSV including the adapter line")
    parser.add_argument("captures", type=Path, help="probe stderr with final pixel checks")
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    try:
        result = analyze_trace(args.trace.read_text(encoding="utf-8"),
                               args.captures.read_text(encoding="utf-8"))
        text = json.dumps(result, indent=2)
        if args.output:
            with args.output.open("x", encoding="utf-8") as fp:
                fp.write(text + "\n")
    except (OSError, ValueError, csv.Error) as exc:
        parser.error(str(exc))
    print(text)


if __name__ == "__main__":
    main()
