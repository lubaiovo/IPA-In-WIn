#!/usr/bin/env python3
"""Read only the existing synthetic texture gate's committed report or prefix."""
import argparse
import json
from pathlib import Path
import re
import sys

from inspect_host_capture import ROOT, load, receipt, require

PLAN = (
    ("astc","native","short_cases=2 output_unchanged=2 recovery=3"),
    ("etc-eac","native","EAC_R_RG=1 signed_equivalence=2 guards=1"),
    ("pvrtc","native","rgba_alpha_102=1 rejected_before_decode=7"),
    ("geometry","native","exact_stripes=6 rejected=12 small_rectangles=110064"),
    ("hdr-bmp","native","raw_half_bytes=280 bmp_bytes=194 exact=1"),
    ("offline-hdr","offline","owned_files=1 rgb_bytes=105 dimensions=7x5 reader_equal=1"),
)
FINAL="owned-texture-result.json"
BMP="s334-owned-hdr/hdr-owned.bmp"
PROGRAMS={"astc":"astc-owned-cpu-probe","etc-eac":"etc-owned-cpu-probe","pvrtc":"pvrtc-owned-cpu-probe",
          "geometry":"compressed-box-cpu-probe","hdr-bmp":"astc-hdr-bmp-cpu-probe"}


def latest_generation(report):
    path=report/"texture-checkpoints"
    if not path.exists() and not path.is_symlink():
        return None
    require(path.resolve()==path and path.is_dir(),"invalid texture checkpoint directory")
    names=sorted(n.name for n in path.iterdir() if re.fullmatch(r"[0-9]{4}[.]json",n.name))
    if not names:
        return None
    require(len(names)<=13 and names==[f"{i:04d}.json" for i in range(1,len(names)+1)],
            "texture checkpoint numbering is not contiguous")
    selected=f"texture-checkpoints/{names[-1]}"
    entry=load(report,selected)
    require(entry is not None and isinstance(entry[0],dict) and type(entry[0].get("generation")) is int
            and entry[0]["generation"]==len(names),"texture checkpoint name/content mismatch")
    return (*entry,selected)


def verify_prefix(report, data):
    require(isinstance(data,dict) and type(data.get("schema")) is int and data["schema"]==1,
            "unsupported texture report schema")
    require(data.get("status") in ("running","failed","passed"),"invalid texture report state")
    steps=data["steps"]
    require(isinstance(steps,list) and len(steps)<=len(PLAN),"invalid number of texture steps")
    counts=dict(native=0,offline=0)
    pending=None
    for i,row in enumerate(steps):
        role,kind,marker=PLAN[i]
        log=role+".log"
        require((row["role"],row["kind"],row["log"])==(role,kind,log),"unexpected texture check order")
        if row["status"]=="passed":
            require(type(row["exit_code"]) is int and row["exit_code"]==0 and
                    isinstance(row["sha256"],str) and re.fullmatch(r"[0-9a-f]{64}",row["sha256"]),
                    f"invalid completed receipt: {role}")
            relative=row["file"]
            if kind=="native":
                require(isinstance(relative,str) and relative.startswith(".build/reports/") and
                        not any(x in ("", ".", "..") for x in relative.split("/")) and
                        re.fullmatch(re.escape(PROGRAMS[role])+r"[A-Za-z0-9_-]{0,45}[.]exe",
                                     relative.split("/")[-1]),f"invalid recorded texture target: {role}")
            else:
                require(relative=="tests/verify_astc_hdr_bmp_cpu.py","wrong recorded offline texture reader")
            require(marker.encode("ascii") in receipt(report,log,row["log_sha256"]),
                    f"missing validated result marker: {role}")
            counts[kind]+=1
        else:
            require(i==len(steps)-1 and row["status"] in ("running","failed"),"later checks after unresolved step")
            if "log_sha256" in row:
                receipt(report,log,row["log_sha256"])
            pending={"role":role,"recorded_status":row["status"]}
    return {"planned":len(PLAN),"verified_native_logs":counts["native"],"verified_offline_logs":counts["offline"],
            "unresolved":pending}


def inspect(report):
    try:
        root=(ROOT/".build"/"reports").resolve()
        p=report.resolve()
        require(root.is_relative_to(ROOT) and p.is_relative_to(root) and p!=root and
                p==report.absolute() and p.is_dir(),"expected a known project texture report folder")
        final_bad=False
        try:
            final=load(p,FINAL)
        except (UnicodeError,json.JSONDecodeError):
            final=None
            final_bad=True
        latest=latest_generation(p)
        if latest is None:
            return 2,{"state":"incomplete","note":"no published texture checkpoints","verified_native_logs":0,
                      "verified_offline_logs":0,"unresolved":None}
        metadata=latest[0]
        seen=verify_prefix(p,metadata)
        if latest_generation(p)!=latest:
            return 2,{"state":"incomplete","note":"texture journal changed during inspection"}
        if metadata["status"]=="running" or final is None:
            note=("unreadable final; only committed prefix verified" if final_bad else "no bound terminal texture result")
            return 2,{"state":"incomplete","note":note,**seen}
        finished,digest=final
        checkpoint=dict(metadata)
        generation=checkpoint.pop("generation")
        require(checkpoint.pop("final_sha256",None)==digest and checkpoint==finished and
                finished["terminal_generation"]==generation,"texture terminal checkpoint mismatch")
        require(type(finished["actual_native_passes"]) is int and
                type(finished["actual_offline_passes"]) is int and
                finished["actual_native_passes"]==seen["verified_native_logs"] and
                finished["actual_offline_passes"]==seen["verified_offline_logs"],"texture receipt counts disagree")
        if finished["status"]=="failed":
            result=1,{"state":"recorded_failure",**seen}
        else:
            require(seen["verified_native_logs"]==5 and seen["verified_offline_logs"]==1 and seen["unresolved"] is None,
                    "terminal texture success missing verifiable steps")
            bmp=finished["bmp"]
            require(bmp["relative"]==BMP and type(bmp["bytes"]) is int and bmp["bytes"]==194,
                    "unexpected texture evidence artifact")
            receipt(p,BMP,bmp["sha256"],194)
            result=0,{"state":"verified_texture_archive","verified_artifacts":1,**seen}
        if latest_generation(p)!=latest or load(p,FINAL)!=final:
            return 2,{"state":"incomplete","note":"texture final authority changed during inspection"}
        return result
    except (OSError,ValueError,KeyError,TypeError,RecursionError) as error:
        return 1,{"state":"invalid_texture_evidence","error":str(error)}


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("report",type=Path)
    status,result=inspect(parser.parse_args().report)
    print(json.dumps(result,ensure_ascii=True,sort_keys=True))
    return status


if __name__=="__main__":
    sys.exit(main())
