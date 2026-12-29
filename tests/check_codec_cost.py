"""Summarize a probe_codecs.py play:avc-* run with IPA_TRACE_VIDEO_COST=1
and IPA_METAL_RETIRE_TRACE=1. Measures command-buffer GPU time, not just draws."""
import csv
import json
from pathlib import Path
import re
import statistics
import sys


def stats(values):
    if not values:
        return "-"
    values = sorted(values)
    return f"{len(values)} median={statistics.median(values):.1f} mean={statistics.mean(values):.1f} p95={values[int(.95*len(values))]}"


def records(log, label):
    for line in log.splitlines():
        if line.startswith("["+label+"] "):
            yield {k: int(v) for k, v in re.findall(r"(\w+)=(-?\d+)", line)}


def check(folder):
    log = (folder / "log").read_text(encoding="utf8", errors="replace")
    output = json.loads((folder / "run.json").read_bytes())["client"]["stdout"]
    print(folder, output)
    cpu = json.loads((folder / "cpu.json").read_bytes())
    print(f"process cores {cpu['cpu']/cpu['wall']:.2f} over {cpu['wall']:.2f} s")
    frames = list(csv.DictReader((folder / "time.csv").read_text().splitlines()))
    decode = list(records(log, "video-decode"))
    writes = list(records(log, "video-write"))
    planes = [r for r in records(log, "video-planes") if r["w"] in (1920,3840)]
    print("decode", stats([r["us"] for r in decode]), "mapped", sum(r["mapped"] for r in decode))
    print("write", stats([r["us"] for r in writes]), "unique outputs", len(set(r["key"] for r in writes)))
    print("convert", stats([r["convert"] for r in planes]))
    print("other upload work", stats([r["other"] for r in planes]))
    print("present", stats([int(r["host_work_us"]) for r in frames]))
    if planes:
        pids = {p["pid"] for p in planes}
        tickets = {(r["pid"], r["ticket"]) for r in records(log, "metal-encode")
                   if r["pid"] in pids and r["draws"] and r["upload_bytes"] >= planes[0]["w"]*planes[0]["h"]*4}
        print("gpu", stats([r["gpu_us"] for r in records(log, "metal-retire") if (r["pid"], r["ticket"]) in tickets]))
        # This counts gaps at the compositor input, not missed scanouts.
        # The luma code wraps every 220 frames, so also check against total.
        marks = [p["middle"] - 16 for p in planes]
        skipped = marks[0]
        seen = 1
        for a, b in zip(marks, marks[1:]):
            if a != b:
                seen += 1
                skipped += (b-a-1) % 220
        print(f"markers {marks[:8]}...{marks[-8:]} distinct consecutive={seen} gaps={skipped} trailing={1200-seen-skipped}")
    if "status=1 error=0" not in output or "ready=1" not in output or not frames:
        raise AssertionError("player did not present")


if __name__ == "__main__":
    for arg in sys.argv[1:]:
        check(Path(arg))
