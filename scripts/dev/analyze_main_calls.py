"""Measure slow foreground SVC time, optionally aligned with tap_drive's first press.

Use IPA_TRACE_MAIN_SVC=1 and tap_drive.py --trace-present. Times are wall
time on the host steady clock, including re-entry and preemption. No inference
about what caused a visible change is made from the first draw after a press.
"""
import argparse
from collections import defaultdict
import csv
import json
from pathlib import Path
import re

from analyze_present_trace import AnalysisError, parse_log, pair_frames


def parse_calls(text):
    header = re.compile(r"version=1 pid=(\d+) count=(\d+) total_ns=(\d+) threshold_ns=(\d+) kept=(\d+) lost=(\d+)")
    entry = re.compile(r"pid=(\d+) start_ns=(\d+) end_ns=(\d+) kind=(bridge|svc) number=(-?\d+) mutex_ns=(\d+) cv_ns=(\d+)")
    summary = None
    calls = []
    for line in text.splitlines():
        if "[main-svc]" in line:
            m = header.fullmatch(line.partition("[main-svc]")[2].strip())
            if summary or not m:
                raise ValueError("bad or multiple main-svc headers")
            summary = dict(zip(("pid","count","total_ns","threshold_ns","kept","lost"), map(int,m.groups())))
        if "[main-call]" in line:
            m = entry.fullmatch(line.partition("[main-call]")[2].strip())
            if not summary or not m or int(m[1]) != summary["pid"]:
                raise ValueError("invalid main-call or mixed traces")
            start, end, mutex, cv = (int(m[k]) for k in (2,3,6,7))
            if ((calls and start < calls[-1][1]) or end-start < summary["threshold_ns"]
                    or mutex+cv > end-start):
                raise ValueError("invalid main-call duration or overlap")
            calls.append((start,end,m[4]+"/"+m[5],mutex,cv))
    if (not summary or summary["lost"] or summary["threshold_ns"] <= 0 or
            len(calls) != summary["kept"] or summary["count"] < len(calls) or
            sum(b-a for a,b,*_ in calls) > summary["total_ns"]):
        raise ValueError("missing or incomplete main-svc trace")
    return summary, calls


def window(calls, begin, end):
    if end <= begin:
        raise ValueError("invalid time range")
    by_call = defaultdict(lambda:dict(count=0, ns=0, max_ns=0, mutex_ns=0, cv_ns=0, clipped=0))
    for a,b,key,mutex,cv in calls:
        elapsed = min(b,end) - max(a,begin)
        if elapsed <= 0:
            continue
        s = by_call[key]
        s["count"] += 1
        s["ns"] += elapsed
        s["max_ns"] = max(s["max_ns"],elapsed)
        # Only the outer endpoints are known. Leave clipped subintervals out.
        if elapsed == b-a:
            s["mutex_ns"] += mutex
            s["cv_ns"] += cv
        else:
            s["clipped"] += 1
    total = sum(s["ns"] for s in by_call.values())
    return dict(begin_ns=begin,end_ns=end,elapsed_ns=end-begin,slow_ns=total,
                unattributed_ns=end-begin-total,
                calls=dict(sorted(by_call.items(),key=lambda item:-item[1]["ns"])))


def analyze(path):
    text = path.read_text(encoding="utf8",errors="replace")
    summary,calls = parse_calls(text)
    result = dict(summary=summary)
    if calls:
        result["recorded_span"] = window(calls,calls[0][0],calls[-1][1])
    folder = path.parent
    if path.name != "run.log" or not (folder/"events.json").exists():
        return result
    events = json.loads((folder/"events.json").read_bytes())["events"]
    if not events:
        return result
    press = events[0]["pressed_qpc_us"] * 1000
    info,records = parse_log(text)
    if not info:
        raise ValueError("missing pointer stages")
    try:
        pair_frames(records)
    except AnalysisError as exc:
        # An execution deadline can stop in the middle of a later draw.
        # Keep the error visible. Only use the independently validated prefix
        # for event alignment; never count a partial draw as complete.
        if exc.code != "unmatched_entry" or not exc.line or json.loads((folder/"events.json").read_bytes()).get("exit") != 124:
            raise
        prefix = [r for r in records if r.line < exc.line]
        pair_frames(prefix)
        result["excluded_tail"] = dict(error=exc.as_dict(), excluded=len(records)-len(prefix))
        records = prefix
    def timestamp(r):
        return r.tick * 1_000_000_000 // info["ticks_per_second"]
    records = [r for r in records if r.pid == summary["pid"] and timestamp(r) >= press]
    main = next((timestamp(r) for r in records if r.stage == 7 and r.phase == 1),None)
    if main:
        result["press_to_main"] = window(calls,press,main)
        draw = next((timestamp(r) for r in records if r.stage in (22,26) and timestamp(r) >= main),None)
        if draw:
            result["main_to_draw"] = window(calls,main,draw)
            result["press_to_draw"] = window(calls,press,draw)
    with (folder/"timing.csv").open() as f:
        rows = list(csv.DictReader(f))
    if rows and int(rows[0]["dxgi_present_us"])*1000 > press:
        raise ValueError("press precedes first presentation")
    for frame in rows:
        presented = int(frame["dxgi_present_us"])*1000
        if presented > press and int(frame["captured"]):
            result["capture_frame"] = int(frame["frame"])
            result["press_to_capture"] = window(calls,press,presented)
            break
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log",type=Path)
    parser.add_argument("--output",type=Path)
    args = parser.parse_args()
    data = json.dumps(analyze(args.log),indent=2)
    if args.output:
        args.output.write_text(data,encoding="utf8")
    else:
        print(data)


if __name__ == "__main__":
    main()
