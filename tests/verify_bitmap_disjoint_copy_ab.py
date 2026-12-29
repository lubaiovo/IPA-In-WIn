"""Verify two fixed generated CPU staging rounds without launching a binary."""
from collections import defaultdict
import csv
import itertools
import json
import math
from pathlib import Path
from statistics import median
import sys

WORK = ("wide_jump","portrait_jump","odd_stripe","same_small","overlap","weak_gap")
MODES = ("reused","rotate")
TARGET = WORK[:2]
SMALL = WORK[2:]
END = "bitmap-copy-AB-finished,workloads=6,modes=2,ab=48,aa=48,no_renderer=1"


def load(path,r):
    log=Path(path).read_text("utf-8-sig").splitlines()
    if log[-1:]!=[END]:
        raise ValueError("missing terminal record")
    exact={}
    buffers={}
    samples=defaultdict(dict)
    for c in csv.reader(log[:-1]):
        if c[0]=="exact":
            _,work,n,old,new=c
            n,old,new=int(n),int(old),int(new)
            if work not in WORK or work in exact or min(old,new)<=0:
                raise ValueError("bad exact fixture")
            if work in WORK[:3]:
                if n!=2 or old-new<4096 or 4*new>3*old:
                    raise ValueError("wrong split decision or staging bytes")
            elif n!=1 or old!=new:
                raise ValueError("wrong fallback")
            if work=="odd_stripe" and (old,new)!=(12300,432):
                raise ValueError("s382 anchor mismatch")
            exact[work]=(n,old,new)
            continue
        tag,rr,work,mode=c[:4]
        if rr!=str(r) or work not in WORK or work not in exact or mode not in MODES:
            raise ValueError("unknown round/workload/mode")
        key=(work,mode)
        if tag=="buffers":
            slots,src,dst=map(int,c[4:])
            if key in buffers or slots!=4 or dst<src or src<=0:
                raise ValueError("invalid disjoint pool sizes")
            buffers[key]=(slots,src,dst)
            continue
        i,order,bank,a,b=c[4:]
        i,bank,a,b=int(i),int(bank),float(a),float(b)
        aa=int(tag=="aa")
        slot=samples[key+(tag,)]
        if (tag not in ("pair","aa") or key not in buffers or i in slot or not 0<=i<48 or
                order!=("AB" if (i+r+aa)%2 else "BA") or bank!=(i//2+r+aa)%2 or
                not math.isfinite(a) or not math.isfinite(b) or min(a,b)<=0):
            raise ValueError("malformed sample/register")
        slot[i]=(a,b,order,bank)
    expected=set(itertools.product(WORK,MODES))
    if set(exact)!=set(WORK) or set(buffers)!=expected or set(samples)!={k+(tag,) for k in expected for tag in ("pair","aa")}:
        raise ValueError("missing group")
    for x in samples.values():
        if len(x)!=48 or any(sum(o==order and p==bank for _,_,o,p in x.values())!=12
                            for order in ("AB","BA") for bank in (0,1)):
            raise ValueError("unbalanced group")
    return exact,buffers,samples


def deltas(group):
    return dict(all=median(b-a for a,b,_,_ in group),AB=median(b-a for a,b,o,_ in group if o=="AB"),
                BA=median(b-a for a,b,o,_ in group if o=="BA"),P0=median(b-a for a,b,_,p in group if p==0),
                P1=median(b-a for a,b,_,p in group if p==1))


def p95(xs):
    return sorted(xs)[math.ceil(.95*len(xs))-1]


def evaluate(paths):
    groups=[]
    for r,path in enumerate(paths,1):
        exact,buffers,samples=load(path,r)
        for work,mode in itertools.product(WORK,MODES):
            pair=tuple(samples[(work,mode,"pair")].values())
            aa=tuple(samples[(work,mode,"aa")].values())
            a,b=[u for u,_,_,_ in pair],[v for _,v,_,_ in pair]
            am,bm=median(a),median(b)
            noise=deltas(aa)
            drift=max(abs(x) for x in noise.values())
            aa_med=median(n for x,y,_,_ in aa for n in (x,y))
            ns=deltas(pair)
            speed=median((x-y)/x for x,y,_,_ in pair)
            stable=drift<=max(aa_med*.05,80 if work in SMALL else 1000)
            overhead=max(ns["all"],bm-am)<=max(.03*am,50) and p95(b)-p95(a)<=max(.05*p95(a),500)
            target_gain=speed>=.25 and -ns["all"]>=10000 and -ns["all"]>2*drift and max(ns.values())<0
            groups.append(dict(round=r,workload=work,mode=mode,rectangles=exact[work][0],baseline_bytes=exact[work][1],
                candidate_bytes=exact[work][2],buffers=buffers[(work,mode)],old_median_ns=am,new_median_ns=bm,
                paired_gain=round(speed,6),pair_delta_ns=ns,neutral_ns=noise,old_p95_ns=p95(a),new_p95_ns=p95(b),
                stable=stable,overhead_gate=overhead,target_pass=target_gain if work in TARGET else None,
                pass_cpu=stable and overhead and (target_gain if work in TARGET else True)))
    if len(groups)!=24:
        raise ValueError("expected two complete sets of CPU controls")
    return dict(groups=groups,pairs=len(groups)*48,controls=len(groups)*48,
                qualifies_cpu_measurement=all(x["pass_cpu"] for x in groups),adopted=False)


if __name__=="__main__":
    if len(sys.argv)!=3:
        raise SystemExit("expected two owned CPU output logs")
    print(json.dumps(evaluate(sys.argv[1:]),indent=2))
