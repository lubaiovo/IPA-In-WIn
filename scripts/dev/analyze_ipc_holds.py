"""Intersect slow foreground IPC acquisitions with observed domain ownership.

Run the dyld runner with IPA_TRACE_IPC_HOLDS=1. For press windows also
enable IPA_TRACE_MAIN_SVC=1 and tap_drive --trace-present. Elapsed times
include preemption. A message tags a send within the interval, not all work
in that interval. Uncovered time is not necessarily idle.
"""
import argparse
from bisect import bisect_right
from collections import defaultdict
from dataclasses import dataclass
import json
from pathlib import Path
import re


@dataclass(frozen=True)
class Lock:
    begin: int
    acquired: int
    end: int
    thread: int
    pid: int
    main: int
    kind: str
    number: int
    message: int
    queries: int = 0
    file_wait: int = 0
    file_query: int = 0

    @property
    def key(self):
        tag = f"{self.pid}/{self.kind}/{self.number}"
        return f"{tag}/msg/{self.message}" if self.message else tag


def parse(lines):
    header = re.compile(r"version=([12]) count=(\d+) threshold_ns=(\d+) kept=(\d+) lost=(\d+) main_wait_ns=(\d+)")
    row = re.compile(r"begin=(\d+) acquired=(\d+) end=(\d+) thread=(\d+) pid=(\d+) main=([01]) "
                     r"kind=(host|timer|svc|bridge|hle|network|worker) number=(-?\d+) message=(-?\d+)"
                     r"(?: queries=(\d+) file_wait=(\d+) file_query=(\d+))?")
    summary, locks, released = None, [], {}
    for line in lines:
        if "[ipc-holds]" in line:
            m = header.fullmatch(line.partition("[ipc-holds]")[2].strip())
            if not m or summary:
                raise ValueError("bad or multiple ipc-holds headers")
            keys = ("version", "count", "threshold_ns", "kept", "lost", "main_wait_ns")
            summary = dict(zip(keys, map(int, m.groups())))
        elif "[ipc-lock]" in line:
            m = row.fullmatch(line.partition("[ipc-lock]")[2].strip())
            if not m or not summary:
                raise ValueError("bad ipc-lock entry")
            if (m[10] is not None) != (summary["version"] == 2):
                raise ValueError("wrong ipc-lock version")
            r = Lock(*map(int, m.groups()[:6]), m[7], *map(int, m.groups("0")[7:]))
            if (r.file_wait + r.file_query > r.end-r.acquired
                    or (not r.queries and (r.file_wait or r.file_query))):
                raise ValueError("invalid descriptor timing")
            if (r.begin > r.acquired or r.acquired > r.end or not r.thread
                    or (locks and r.acquired < locks[-1].end)
                    or r.begin < released.get(r.thread, 0)):
                raise ValueError("impossible lock ordering")
            released[r.thread] = r.end
            locks.append(r)
    if (not summary or not summary["threshold_ns"] or summary["lost"]
            or summary["count"] < len(locks) or summary["kept"] != len(locks)
            or sum(r.acquired-r.begin for r in locks if r.main) > summary["main_wait_ns"]):
        raise ValueError("incomplete ipc-holds trace")
    return summary, locks


def window(locks, threshold, start, end):
    if start >= end:
        raise ValueError("empty window")
    ends = [r.end for r in locks]
    waits = []
    owners = defaultdict(int)
    callers = defaultdict(int)
    pairs = defaultdict(int)
    detail = defaultdict(lambda: dict(ns=0, intervals=0, queries=0, wait_min_ns=0,
                                     wait_max_ns=0, query_min_ns=0, query_max_ns=0))
    last = 0
    for i, r in enumerate(locks):
        if not r.main or r.acquired-r.begin < threshold:
            continue
        a, b = max(start, r.begin), min(end, r.acquired)
        if a >= b:
            continue
        if a < last:
            raise ValueError("overlapping foreground waiters")
        last = b
        callers[r.key] += b-a
        covered = 0
        largest = None
        for j in range(bisect_right(ends, a, 0, i), i):
            other = locks[j]
            if other.acquired >= b:
                break
            ns = min(other.end, b) - max(other.acquired, a)
            if ns <= 0:
                continue
            owners[other.key] += ns
            # The inner timestamps are not known. For a partially covered
            # hold, give rigorous bounds rather than prorating its duration.
            d = detail[other.key]
            d["ns"] += ns
            d["intervals"] += 1
            d["queries"] += other.queries
            outside = other.end - other.acquired - ns
            for name, duration in (("wait", other.file_wait), ("query", other.file_query)):
                d[name+"_min_ns"] += max(0, duration-outside)
                d[name+"_max_ns"] += min(duration, ns)
            pairs[r.key+" <- "+other.key] += ns
            covered += ns
            if not largest or ns > largest["ns"]:
                largest = dict(owner=other.key, thread=other.thread, ns=ns,
                               acquired=other.acquired, end=other.end)
        waits.append(dict(caller=r.key, begin=a, end=b, ns=b-a, covered_ns=covered, largest=largest))
    def ranked(data):
        return dict(sorted(data.items(), key=lambda pair: -pair[1]))
    return dict(begin_ns=start, end_ns=end, waits=len(waits), slow_wait_ns=sum(callers.values()),
                covered_ns=sum(owners.values()), uncovered_ns=sum(callers.values())-sum(owners.values()),
                callers_ns=ranked(callers), owners_ns=ranked(owners), pairs_ns=ranked(pairs),
                descriptor_bounds={key: detail[key] for key in ranked(owners) if detail[key]["queries"]},
                longest=sorted(waits, key=lambda w: -w["ns"])[:12])


def analyze(path):
    with path.open(encoding="utf8", errors="replace") as f:
        summary, locks = parse(f)
    result = dict(summary=summary)
    if locks:
        threshold = summary["threshold_ns"]
        result["recorded_span"] = window(locks, threshold, min(r.begin for r in locks), locks[-1].end+1)
        if path.name == "run.log" and (path.parent/"events.json").exists():
            from analyze_main_calls import analyze as analyze_calls
            calls = analyze_calls(path)
            if any(r.main and r.pid != calls["summary"]["pid"] for r in locks):
                raise ValueError("main PID mismatch")
            for name in ("press_to_main", "main_to_draw", "press_to_draw", "press_to_capture"):
                if name in calls:
                    w = calls[name]
                    result[name] = window(locks, threshold, w["begin_ns"], w["end_ns"])
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    data = json.dumps(analyze(args.log), indent=2)
    if args.output:
        args.output.write_text(data, encoding="utf8")
    else:
        print(data)
