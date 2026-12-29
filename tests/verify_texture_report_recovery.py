#!/usr/bin/env python3
"""Read-only texture report checks with deliberately owned partial copies."""
import argparse
import hashlib
import json
from pathlib import Path
import sys

ROOT=Path(__file__).resolve().parents[1]
sys.path.insert(0,str(ROOT/"scripts/dev"))
import inspect_owned_texture as reader


def require(value, why):
    if not value:
        raise ValueError(why)


def copy(path,target):
    with target.open("xb") as out:
        out.write(path.read_bytes())


def clone(archive, target, complete, including_terminal=True):
    target.mkdir()
    folder=target/"texture-checkpoints"
    folder.mkdir()
    files=sorted((archive/"texture-checkpoints").glob("*.json"))
    for f in ((files if including_terminal else files[:-1]) if complete else files[:3]):
        copy(f,folder/f.name)
    result=json.loads((archive/reader.FINAL).read_bytes())
    for item in (result["steps"] if complete else result["steps"][:2]):
        copy(archive/item["log"],target/item["log"])
    if complete:
        copy(archive/reader.FINAL,target/reader.FINAL)
        (target/"s334-owned-hdr").mkdir()
        copy(archive/reader.BMP,target/reader.BMP)


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archived_fixture",type=Path)
    parser.add_argument("new_checks",type=Path)
    args=parser.parse_args()
    archive=args.archived_fixture.resolve()
    checks=args.new_checks.resolve()
    reports=(ROOT/".build"/"reports").resolve()
    require(archive.is_relative_to(reports) and checks.is_relative_to(reports) and archive.is_dir() and
            not checks.exists() and checks.parent.is_dir(),"expected existing report plus a fresh owned check folder")
    recorded=json.loads((archive.parent/"stage-verification.json").read_bytes())
    final=archive/reader.FINAL
    old_hash=hashlib.sha256(final.read_bytes()).hexdigest()
    require(recorded["stage"]=="s336" and recorded["texture_gate_sha256"]==old_hash,"wrong s336 archive")
    code,report=reader.inspect(archive)
    require(code==0 and report["verified_native_logs"]==5 and report["verified_offline_logs"]==1
            and report["verified_artifacts"]==1,"actual s336 texture report did not verify")
    checks.mkdir()
    interrupted=checks/"mock-stopped-at-second"
    clone(archive,interrupted,False)
    # A real-looking raw log for an unfinished test must not be counted.
    (interrupted/"texture-checkpoints/0004.json.pending").write_text("{",encoding="ascii")
    code,result=reader.inspect(interrupted)
    require(code==2 and result["verified_native_logs"]==1 and result["verified_offline_logs"]==0 and
            result["unresolved"]=={"role":"etc-eac","recorded_status":"running"},"pending texture result promoted")
    copy(archive/reader.FINAL,interrupted/reader.FINAL)
    code,result=reader.inspect(interrupted)
    require(code==2 and result["verified_native_logs"]==1,"bare final promoted before terminal")
    all_pending=checks/"all-logs-no-terminal"
    clone(archive,all_pending,True,including_terminal=False)
    code,result=reader.inspect(all_pending)
    require(code==2 and result["verified_native_logs"]==5 and result["verified_offline_logs"]==1
            and result["unresolved"] is None,"all receipt logs unexpectedly replaced the missing terminal")
    gaps=checks/"mock-gap"
    clone(archive,gaps,False)
    (gaps/"texture-checkpoints/0006.json").write_text("{}",encoding="ascii")
    code,result=reader.inspect(gaps)
    require(code==1 and "not contiguous" in result["error"],"missing committed number ignored")
    bad_bmp=checks/"bad-owned-artifact-copy"
    clone(archive,bad_bmp,True)
    data=bytearray((bad_bmp/reader.BMP).read_bytes())
    data[-1]^=1
    (bad_bmp/reader.BMP).write_bytes(data)
    code,result=reader.inspect(bad_bmp)
    require(code==1 and "modified evidence" in result["error"],"altered owned BMP accepted")
    bad_terminal=checks/"bad-terminal-copy"
    clone(archive,bad_terminal,True)
    terminal=bad_terminal/"texture-checkpoints/0013.json"
    doc=json.loads(terminal.read_bytes())
    doc["final_sha256"]="0"*64
    terminal.write_text(json.dumps(doc),encoding="utf-8")
    code,result=reader.inspect(bad_terminal)
    require(code==1 and "terminal checkpoint mismatch" in result["error"],"altered terminal accepted")

    saved_latest=reader.latest_generation
    visits=0
    def simulated_change(report):
        nonlocal visits
        visits+=1
        return saved_latest(report) if visits==1 else None
    reader.latest_generation=simulated_change
    try:
        code,result=reader.inspect(archive)
    finally:
        reader.latest_generation=saved_latest
    require(code==2 and "changed during inspection" in result["note"],"concurrent snapshot change treated as final")
    require(hashlib.sha256(final.read_bytes()).hexdigest()==old_hash,"original archive changed")
    print("texture-cert-cpu: historical=6 verified_prefix=1 unknown=1 bare_final_incomplete=1 all_receipts_no_terminal=1")
    print("texture-cert-cpu: gap_rejected=1 altered_bmp_rejected=1 terminal_mismatch_rejected=1 view_change_unknown=1 real_probe_launches=0")
    return 0


if __name__=="__main__":
    sys.exit(main())
