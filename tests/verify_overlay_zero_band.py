# Read two exact-test/paired-timing logs. No measurements are generated here.
from collections import defaultdict
import csv
import itertools
import json
import math
from pathlib import Path
from statistics import median
import sys

SAMPLES = 48
WORKLOADS = ("zero4k", "long_bars", "sparse", "dense", "short_bands",
             "tiny_odd", "opposite_edge", "odd_narrow")
MODES = ("reused", "rotate")
TARGETS = ("zero4k", "long_bars")
TINY = ("dense", "tiny_odd", "opposite_edge", "odd_narrow")
EXACT = "zero-band-exact,small=13608,band_edges=120,invalid=8,device=0"
TERMINAL = "zero-band-finished,workloads=8,modes=2,pairs_per_mode=48,no_frame_or_gpu=1"

def load(path, r):
    lines = Path(path).read_text(encoding="utf-8-sig").splitlines()
    if not lines or lines[0] != EXACT or lines[-1] != TERMINAL:
        raise ValueError("missing exact or terminal receipt")
    groups = defaultdict(dict)
    buffers = {}
    for fields in csv.reader(lines[1:-1]):
        marker, run, work, mode = fields[:4]
        key = (work, mode)
        if run != str(r) or work not in WORKLOADS or mode not in MODES:
            raise ValueError("unknown round, workload or mode")
        if marker == "buffers":
            slots, size = map(int, fields[4:])
            if key in buffers or slots < 3 or size <= 0 or (work in TARGETS and slots*size < 96*1024*1024):
                raise ValueError("source pool not as registered")
            buffers[key] = slots*size
            continue
        ix, order, pool, a, b = fields[4:]
        i, pool, a, b = int(ix), int(pool), float(a), float(b)
        if (marker != "pair" or key not in buffers or not 0 <= i < SAMPLES or i in groups[key]
                or order != ("AB" if (i+r) % 2 else "BA")
                or pool != ((i//2+r)%2 if mode=="rotate" else 0)
                or not (math.isfinite(a) and math.isfinite(b) and min(a,b)>0)):
            raise ValueError("malformed, duplicate, or unbalanced sample")
        groups[key][i] = (a, b, order, pool)
    expected = set(itertools.product(WORKLOADS, MODES))
    if set(groups) != expected or set(buffers) != expected or any(len(x) != SAMPLES for x in groups.values()):
        raise ValueError("unpaired sample group")
    return groups, buffers

def q95(values):
    return sorted(values)[math.ceil(0.95*len(values))-1]

def evaluate(paths):
    result = []
    for r, path in enumerate(paths, 1):
        groups, buffers = load(path, r)
        for (work, mode), samples in groups.items():
            vals = tuple(samples.values())
            a, b, order, pool = zip(*vals)
            ma, mb = median(a), median(b)
            delta = median([y-x for x,y,_,_ in vals])
            speed = median([(x-y)/x for x,y,_,_ in vals])
            ab = median(y-x for x,y,o,_ in vals if o=="AB")
            ba = median(y-x for x,y,o,_ in vals if o=="BA")
            p0 = median(y-x for x,y,_,p in vals if p==0)
            p1 = median(y-x for x,y,_,p in vals if p==1) if mode=="rotate" else None
            pa, pb = q95(a), q95(b)
            median_floor, p95_floor = (30,60) if work in TINY else (250,500)
            control = (delta<=max(0.03*ma,median_floor)
                       and mb-ma<=max(0.03*ma,median_floor)
                       and pb-pa<=max(0.05*pa,p95_floor))
            target = work in TARGETS
            gain = (speed>=0.10 and -delta>=10000 and ab<0 and ba<0
                    and p0<0 and (p1 is None or p1<0))
            result.append(dict(round=r, workload=work, mode=mode, pairs=len(vals),
                               old_median_ns=ma, new_median_ns=mb, median_delta_ns=delta,
                               median_paired_speedup_fraction=round(speed, 6),
                               ab_delta_ns=ab, ba_delta_ns=ba, pool0_delta_ns=p0, pool1_delta_ns=p1,
                               bytes_per_pool=buffers[(work,mode)],
                               old_p95_ns=pa, new_p95_ns=pb, target=target,
                               gain_gate=gain if target else None, no_regression_gate=control,
                               passed=control and (not target or gain)))
    return dict(promotion_gate=all(x["passed"] for x in result), samples=sum(x["pairs"] for x in result), groups=result)

if __name__ == "__main__":
    if len(sys.argv)!=3:
        raise SystemExit("expected round-1.txt and round-2.txt")
    print(json.dumps(evaluate(sys.argv[1:]), indent=2))
