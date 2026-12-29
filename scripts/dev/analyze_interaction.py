"""Check repeated tap_drive round trips against a pixel-labelled Studio case.

Times refer to the first captured target state, including any sampling delay.
Do not count the button highlight as a completed transition.
"""
import argparse
import csv
import json
import math
from pathlib import Path
import struct

if __package__:
    from .analyze_frame_content import analyze, distribution
else:
    from analyze_frame_content import analyze, distribution


def matches(path, pixels, points):
    data = path.read_bytes()  # already validated by analyze()
    offset, _, width, height = struct.unpack_from("<IIii", data, 10)
    w, h = points
    if width * h != -height * w or not pixels:
        raise ValueError("wrong display or empty state")
    for x, y, r, g, b in pixels:
        if not (0 <= x < w and 0 <= y < h and all(0 <= c <= 255 for c in (r, g, b))):
            raise ValueError("invalid reference pixel")
        row = min(-height - 1, round(y * -height / h))
        col = min(width - 1, round(x * width / w))
        at = offset + 4 * (row * width + col)
        if any(abs(actual - ref) > 24 for actual, ref in zip(data[at:at+3], (b, g, r))):
            return False
    return True


def resource_summary(log, events, seconds):
    samples = log["samples"]
    if log["host_timeout"] or len(samples) < 2 or any("error" in s for s in samples):
        raise ValueError("timeout or incomplete resource sampling")
    for row in samples:
        if (not math.isfinite(row["elapsed_s"]) or row["elapsed_s"] < 0
                or min(row["cpu_100ns"], row["working_set"], row["private_bytes"]) < 0
                or row["peak_working_set"] < row["working_set"]):
            raise ValueError("invalid resource sample")
    gaps = []
    for prev, cur in zip(samples, samples[1:]):
        gaps.append(cur["elapsed_s"] - prev["elapsed_s"])
        if gaps[-1] <= 0 or cur["cpu_100ns"] < prev["cpu_100ns"]:
            raise ValueError("non-monotonic resource log")
    if (samples[0]["elapsed_s"] > events[0]["pressed"]
            or samples[-1]["elapsed_s"] < events[-1]["elapsed"]
            or samples[-1]["cpu_100ns"] / 1e7 != log["final_cpu_s"]):
        raise ValueError("resource log does not cover input or disagrees with CPU total")
    result = dict(cpu_s=log["final_cpu_s"], samples=len(samples), max_gap_s=max(gaps),
                  peak_working_set=max(row["peak_working_set"] for row in samples),
                  peak_private_bytes=max(row["private_bytes"] for row in samples))
    # Never substitute teardown data for an observation near the configured end.
    for key, when in [("first_input", events[0]["pressed"]), ("last_input", events[-1]["pressed"]),
                      ("before_end", seconds - 1)]:
        result[key] = (min(samples[:-1], key=lambda row: abs(row["elapsed_s"] - when))
                       if samples[0]["elapsed_s"] <= when <= samples[-2]["elapsed_s"] else None)
    return result


def verify(folder, case, rounds):
    content = analyze(folder)
    evidence = json.loads((folder / "events.json").read_bytes())
    report = json.loads((folder / "run.json").read_bytes())
    steps = case["steps"]
    if (rounds < 1 or len(steps) < 3 or steps[-1] != {k: v for k, v in steps[0].items() if k != "tap"}
            or case["bundle"] != evidence["bundle"] or case["sha256"] != evidence["ipa"]):
        raise ValueError("case does not match the recorded round trip")
    events = evidence["events"]
    if len(events) != rounds * (len(steps)-1) or len(events) != len(evidence["expected_taps"]):
        raise ValueError(f"incomplete gestures: {len(events)}")
    if (report["server"]["fault"] or content["fault"] or content["exit"] not in (0, 124)
            or evidence["exit"] != content["exit"] or any(evidence["drags"])
            or len(evidence["drags"]) != len(events)
            or evidence["captured"] != len(content["checked_bitmaps"])
            or report["network_enabled"] != evidence["network"]):
        raise ValueError("fault, unexpected gesture or inconsistent run")
    with (folder / "timing.csv").open(encoding="ascii", newline="") as f:
        rows = list(csv.DictReader(f))
    captured = {("frame.bmp" if i == 1 else f"frame-{i}.bmp"): int(rows[i-1]["dxgi_present_us"])
                for i in content["checked_bitmaps"]}
    points = evidence["size_pt"]
    times = [event["pressed_qpc_us"] for event in events]
    # tap_drive records the same monotonic instant twice, once relative to
    # process start and once rounded to absolute QPC microseconds.
    origins = [t - e["pressed"] * 1e6 for t, e in zip(times, events)]
    if (not all(math.isfinite(v) for v in origins) or max(origins) - min(origins) > 1.001
            or any(not 0 <= e["pressed"] <= e["elapsed"] < float("inf") for e in events)
            or any(a["elapsed"] >= b["pressed"] for a, b in zip(events, events[1:]))):
        raise ValueError("inconsistent input timeline")
    transitions = []
    for i, event in enumerate(events):
        step = i % (len(steps)-1)
        source, target = steps[step:step+2]
        before = event["before"]
        lower = times[i-1] if i else 0
        upper = times[i+1] if i+1 < len(events) else float("inf")
        tap = [event["x"], event["y"]]
        latest = next((name for name in reversed(captured) if captured[name] <= times[i]), None)
        if (tap != source["tap"] or event["end"] != tap or before not in captured
                or latest != before or tap != evidence["expected_taps"][i][0][:2]
                or not lower < captured[before] <= times[i] < upper
                or not matches(folder / before, source["pixels"], points)
                or matches(folder / before, target["pixels"], points)):
            raise ValueError(f"wrong initial state or gesture {i+1}")
        for name, stamp in captured.items():
            if (times[i] < stamp < upper and matches(folder / name, target["pixels"], points)
                    and not matches(folder / name, source["pixels"], points)):
                transitions.append(dict(source=source["state"], target=target["state"], before=before,
                                        after=name, elapsed_ms=(stamp-times[i])/1000))
                break
        else:
            raise ValueError(f"missing target state after gesture {i+1}")
    stats = {name: distribution([t["elapsed_ms"] for t in transitions if t["target"] == name])
             for name in sorted({t["target"] for t in transitions})}
    stats["all"] = distribution([t["elapsed_ms"] for t in transitions])
    resources = None
    if evidence.get("resource_interval_seconds"):
        log = json.loads((folder / "resources.json").read_bytes())
        resources = resource_summary(log, events, evidence["seconds"])
    return dict(rounds=rounds, bundle=evidence["bundle"], ipa=evidence["ipa"], runner=evidence["runner"],
                shim=evidence["shim"], scene=evidence["scene"], renderer=evidence["renderer"],
                network=evidence["network"], observation_s=evidence["seconds"],
                first_frame_us=report["client"]["first_present_after_start_us"], content=content,
                transitions=transitions, input_to_captured_state_ms=stats,
                resources=resources, service_shutdown=report["service_shutdown"])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    parser.add_argument("case", type=Path)
    parser.add_argument("--rounds", type=int, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    result = verify(args.folder, json.loads(args.case.read_bytes()), args.rounds)
    with args.output.open("x", encoding="utf8") as out:
        json.dump(result, out, indent=2, ensure_ascii=False)
    print(result["input_to_captured_state_ms"])


if __name__ == "__main__":
    main()
