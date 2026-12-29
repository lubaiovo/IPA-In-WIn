# Two fixed pairs of generated A/B and A/A logs. No timer or native execution.
import csv
import itertools
import json
import math
from pathlib import Path
from statistics import median
import sys
from collections import defaultdict

WORK = ("zero4k", "long_bars", "sparse", "dense", "short_bands", "tiny_odd", "opposite_edge", "odd_narrow")
MODES = ("reused", "rotate")
TARGETS = ("zero4k", "long_bars")
TINY = ("dense", "tiny_odd", "opposite_edge", "odd_narrow")
COUNT = 48
EXACT = ("sse2-block-exact,small=13608,band_edges=120,invalid=8,device=0",
         "sse2-block-lanes,exact_checks=2080,shape_anchors=3,device=0")
END = "sse2-block-finished,workloads=8,modes=2,pairs_per_mode=48,aa_per_mode=48,no_frame_or_gpu=1"


def read(path, r):
    lines = Path(path).read_text(encoding="utf-8-sig").splitlines()
    if tuple(lines[:2]) != EXACT or lines[-1:] != [END]:
        raise ValueError("missing exactness or terminal records")
    pool_bytes = {}
    groups = defaultdict(dict)
    for cells in csv.reader(lines[2:-1]):
        tag, rnd, name, mode = cells[:4]
        key = (name, mode)
        if rnd != str(r) or name not in WORK or mode not in MODES:
            raise ValueError("unexpected round or fixture")
        if tag == "buffers":
            slots, size = map(int,cells[4:])
            if key in pool_bytes or slots < 3 or size <= 0 or (name in TARGETS and slots*size < 96*1024*1024):
                raise ValueError("wrong fixture pool size")
            pool_bytes[key] = slots*size
            continue
        index, order, bank, a, b = cells[4:]
        group = groups[key+(tag,)]
        index, bank, a, b = int(index), int(bank), float(a), float(b)
        if (key not in pool_bytes or tag not in ("pair","aa") or index in group or not 0 <= index < COUNT
                or order != ("AB" if (index+r)%2 else "BA") or bank != (index//2+r)%2
                or not math.isfinite(a) or not math.isfinite(b) or min(a,b)<=0):
            raise ValueError("unbalanced or malformed CPU pair")
        group[index] = (a,b,order,bank)
    expected = set(itertools.product(WORK,MODES))
    if set(pool_bytes)!=expected or set(groups)!={key+(tag,) for key in expected for tag in ("pair","aa")}:
        raise ValueError("missing CPU group")
    for values in groups.values():
        if len(values)!=COUNT or any(sum(o==order and p==pool for _,_,o,p in values.values())!=12
                                    for order in ("AB","BA") for pool in (0,1)):
            raise ValueError("unbalanced CPU group")
    return groups,pool_bytes


def directional(values):
    return {"all": median(b-a for a,b,_,_ in values),
            "ab": median(b-a for a,b,o,_ in values if o=="AB"),
            "ba": median(b-a for a,b,o,_ in values if o=="BA"),
            "pool0": median(b-a for a,b,_,p in values if p==0),
            "pool1": median(b-a for a,b,_,p in values if p==1)}


def p95(values):
    return sorted(values)[math.ceil(.95*len(values))-1]


def evaluate(paths):
    groups = []
    for r,path in enumerate(paths,1):
        readback,pool_bytes = read(path,r)
        for name,mode in itertools.product(WORK,MODES):
            pair = tuple(readback[(name,mode,"pair")].values())
            aa = tuple(readback[(name,mode,"aa")].values())
            pa,pb = [a for a,_,_,_ in pair],[b for _,b,_,_ in pair]
            ma,mb = median(pa),median(pb)
            diff = directional(pair)
            neutral = directional(aa)
            noise = max(abs(v) for v in neutral.values())
            aa_ref = median(x for a,b,_,_ in aa for x in (a,b))
            small=name in TINY
            noise_gate = noise<=max(.05*aa_ref,30 if small else 500)
            median_limit,p95_limit=(30,60) if small else (250,500)
            no_regression=(diff["all"]<=max(.03*ma,median_limit)
                           and mb-ma<=max(.03*ma,median_limit)
                           and p95(pb)-p95(pa)<=max(.05*p95(pa),p95_limit))
            speed=median((a-b)/a for a,b,_,_ in pair)
            gain_gate=speed>=.10 and -diff["all"]>=10000 and -diff["all"]>2*noise and max(diff.values())<0
            is_target=name in TARGETS
            groups.append(dict(round=r,workload=name,mode=mode,pairs=len(pair),controls=len(aa),
                bytes_per_pool=pool_bytes[(name,mode)],old_median=ma,new_median=mb,
                old_p95=p95(pa),new_p95=p95(pb),pair_ns=diff,neutral_ns=neutral,
                paired_speedup=round(speed,6),multiple_noise_floor=2*noise,
                noise_gate=noise_gate,no_regression_gate=no_regression,target_gain_gate=gain_gate if is_target else None,
                passed=noise_gate and no_regression and (gain_gate if is_target else True)))
    if len(groups)!=32:
        raise ValueError("expected exactly two complete independent processes")
    return dict(adoption_candidate=all(x["passed"] for x in groups),production_edited=False,
                groups=groups,pairs=sum(x["pairs"] for x in groups),controls=sum(x["controls"] for x in groups))


if __name__ == "__main__":
    if len(sys.argv)!=3:
        raise SystemExit("expected two fixed generated round logs")
    print(json.dumps(evaluate(sys.argv[1:]),indent=2))
