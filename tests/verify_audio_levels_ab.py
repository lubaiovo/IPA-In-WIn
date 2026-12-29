# Read two existing owned audio timing logs. No execution occurs here.
import csv
import json
import math
from pathlib import Path
from statistics import median
import sys

WORK=("stereo480","stereo4096","tail479","quiet480","short3","split5","short1")
PRIMARY={"stereo480":250,"stereo4096":1500}
TINY={"short3","split5","short1"}
SAMPLES=48

def read(path,round_):
    records={x:{} for x in WORK}
    same={x:{} for x in PRIMARY}
    lines=Path(path).read_text("utf-8-sig").splitlines()
    if not lines or lines[0]!="audio-levels-ab-exact,4096,192,tail_signed_zero=1,peak_goldens=2,device=0" or lines[-1]!="audio-levels-ab-finished,workloads=7,paired=48,production=0,device=0":
        raise ValueError("exact or terminal receipt missing")
    for fields in csv.reader(lines[1:-1]):
        label,rr,work,index=fields[:4]
        if label=="same":
            a,b=map(float,fields[4:])
            i=int(index)
            if (rr!=str(round_) or work not in same or not 0<=i<24 or i in same[work]
                or not (math.isfinite(a) and math.isfinite(b) and min(a,b)>0)):
                raise ValueError("invalid same-path telemetry control")
            same[work][i]=abs(a-b)
            continue
        order,a,b=fields[4:]
        ix,a,b=int(index),float(a),float(b)
        if (label!="pair" or rr!=str(round_) or work not in records or not 0<=ix<SAMPLES
            or ix in records[work] or order!=("AB" if (ix+round_)%2 else "BA")
            or not (math.isfinite(a) and math.isfinite(b) and min(a,b)>0)):
            raise ValueError("invalid paired telemetry measurement")
        records[work][ix]=(a,b,order)
    if any(len(row)!=SAMPLES for row in records.values()) or any(len(row)!=24 for row in same.values()):
        raise ValueError("missing paired telemetry measurement")
    return records,{work:median(row.values()) for work,row in same.items()}

def p95(values):
    return sorted(values)[math.ceil(0.95*len(values))-1]

def evaluate(paths):
    items=[]
    for r,p in enumerate(paths,1):
        records, noise = read(p,r)
        for work,rec in records.items():
            a,b,order=zip(*rec.values())
            old,new=median(a),median(b)
            delta=median(y-x for x,y in zip(a,b))
            fraction=median((x-y)/x for x,y in zip(a,b))
            ab=median(y-x for x,y,o in zip(a,b,order) if o=="AB")
            ba=median(y-x for x,y,o in zip(a,b,order) if o=="BA")
            before,after=p95(a),p95(b)
            floor,tail=(25,50) if work in TINY else (250,500)
            guard=(delta<=max(.05*old,floor) and new-old<=max(.05*old,floor) and after-before<=max(.10*before,tail))
            same_good=work not in PRIMARY or noise[work]<=PRIMARY[work]/3
            gain=work not in PRIMARY or (fraction>=.15 and -delta>=PRIMARY[work] and ab<0 and ba<0 and same_good)
            items.append(dict(round=r,work=work,pairs=len(a),old_ns=old,new_ns=new,paired_delta_ns=delta,
                              speedup_fraction=round(fraction,6),old_p95_ns=before,new_p95_ns=after,
                              ab_delta_ns=ab,ba_delta_ns=ba,same_path_abs_median_ns=noise.get(work),
                              gain=bool(gain),guard=bool(guard),passes=bool(gain and guard)))
    return dict(promotion_gate=all(row["passes"] for row in items),pairs=sum(row["pairs"] for row in items),groups=items)

if __name__=="__main__":
    if len(sys.argv)!=3:
        raise SystemExit("expected two owned audio round logs")
    print(json.dumps(evaluate(sys.argv[1:]),indent=2))
