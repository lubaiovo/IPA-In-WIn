#!/usr/bin/env python3
"""Exercise report recovery with mock children, never actual probe execution."""
import argparse
import hashlib
import json
from pathlib import Path
import sys
from types import SimpleNamespace

ROOT=Path(__file__).resolve().parents[1]
sys.path.insert(0,str(ROOT/"scripts/dev"))
import inspect_host_capture as inspector
import verify_host_capture as gate


class MockPowerLoss(BaseException):
    pass


def require(value, why):
    if not value:
        raise ValueError(why)


def emit(path,data):
    with path.open("xb") as out:
        out.write(data)


def mock_run(archive, report, records, stop=None):
    report.mkdir()
    original=gate.run_build
    invoked=[]
    hashes={"sse2":{},"scalar-lut":{}}
    for item in records:
        if item["kind"]=="native":
            path=ROOT/item["executable"]
            mode="sse2" if item["name"].startswith("sse2-") else "scalar-lut"
            target=path.stem.removesuffix("-s326-"+mode)
            hashes[mode][target]=(path,item["exe_sha256"])

    def fake(command, **options):
        if stop is not None and len(invoked)==stop:
            invoked.append("uncommitted")
            raise MockPowerLoss()
        item=records[len(invoked)]
        invoked.append(item["name"])
        if item["kind"]=="native":
            require(Path(command[0])==ROOT/item["executable"],"wire order or allowlisted path mismatch")
            for name in ("s321-author-fixtures","s324-owned-sse2","s324-owned-scalar-lut"):
                if str(report/name) in command:
                    for file in sorted((archive/name).iterdir()):
                        emit(report/name/file.name,file.read_bytes())
        return SimpleNamespace(stdout=(archive/item["log"]).read_bytes(),returncode=0)

    gate.run_build=fake
    try:
        try:
            result=gate.complete(report,hashes,False)
        except MockPowerLoss:
            require(stop is not None and invoked[-1]=="uncommitted","unexpected simulated halt")
            result=None
    finally:
        gate.run_build=original
    return result,invoked


def clone_partial(src,dest,logs):
    dest.mkdir()
    folder=dest/"host-capture-journal"
    folder.mkdir()
    for original in (src/"host-capture-journal").iterdir():
        emit(folder/original.name,original.read_bytes())
    for name in logs:
        emit(dest/name,(src/name).read_bytes())


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("s326_archive",type=Path)
    parser.add_argument("new_fixture",type=Path)
    args=parser.parse_args()
    src=args.s326_archive.resolve()
    out=args.new_fixture.resolve()
    base=(ROOT/".build"/"reports").resolve()
    require(src.is_relative_to(base) and out.is_relative_to(base) and not out.exists() and out.parent.is_dir(),
            "expected authorized archive and a brand-new owned fixture folder")
    old=(src/"host-capture-result.json").read_bytes()
    old_hash=hashlib.sha256(old).hexdigest()
    stage_pins=json.loads((src.parent/"stage-verification.json").read_text("utf-8"))
    require(stage_pins.get("stage")=="s326" and old_hash==stage_pins["suite_result_sha256"],
            "unexpected s326 historical result")
    code, original=inspector.inspect_report(src)
    require(code==0 and original["verified_native_logs"]==11 and original["verified_downstream_logs"]==3,
            "s326 archived final should still inspect")
    records=json.loads(old)["probes"]
    out.mkdir()
    partial=out/"simulated-interruption"
    passed, runs=mock_run(src,partial,records,2)
    require(passed is None and runs==["sse2-picture","sse2-placement-mock","uncommitted"],
            "mock child sequence not exact")
    require(not (partial/"host-capture-result.json").exists(),"interruption left a false final")
    # A raw byte log that might arrive before a crash is still uncommitted.
    emit(partial/"sse2-memory-bmp.log",(src/"sse2-memory-bmp.log").read_bytes())
    emit(partial/"host-capture-journal/0006.pending.json",b"{")
    code, pending=inspector.inspect_report(partial)
    require(code==2 and pending["verified_native_logs"]==2 and pending["verified_downstream_logs"]==0 and
            pending["unresolved"]=={"name":"sse2-memory-bmp","recorded_status":"running"},
            "verified an interrupted child or lost known previous checks")

    logs=("sse2-picture.log","sse2-placement-mock.log")
    corrupt=out/"corrupted-log"
    clone_partial(partial,corrupt,logs)
    with (corrupt/logs[0]).open("ab") as stream:
        stream.write(b"synthetic corruption\n")
    code, result=inspector.inspect_report(corrupt)
    require(code==1 and result.get("state")=="invalid_evidence" and "modified evidence" in result["error"],
            "altered checkpoint log incorrectly verified")

    unreadable=out/"half-final"
    clone_partial(partial,unreadable,logs)
    emit(unreadable/"host-capture-result.json",b"{")
    code, result=inspector.inspect_report(unreadable)
    require(code==2 and result["verified_native_logs"]==2 and len(result["notes"])==2,
            "truncated finish did not fall back to the safe prefix")

    gap=out/"noncontiguous-generations"
    clone_partial(partial,gap,logs)
    emit(gap/"host-capture-journal/0010.json",b"{}")
    code, result=inspector.inspect_report(gap)
    require(code==1 and "not contiguous" in result["error"],"gapped journal accepted")

    complete=out/"simulated-terminal"
    final, simulated=mock_run(src,complete,records)
    code, result=inspector.inspect_report(complete)
    require(len(simulated)==14 and final["status"]=="passed" and code==0 and result["verified_artifacts"]==5,
            "new terminal mock did not fully verify")

    only_final=out/"no-terminal-checkpoint"
    only_final.mkdir()
    recorded=(complete/"host-capture-result.json").read_bytes()
    emit(only_final/"host-capture-result.json",recorded)
    code, result=inspector.inspect_report(only_final)
    require(code==2 and "no terminal checkpoint" in result["notes"][0],"bare final considered committed")
    with_wrong=out/"wrong-terminal-checkpoint"
    with_wrong.mkdir()
    emit(with_wrong/"host-capture-result.json",recorded)
    terminal,_,last_name=inspector.latest_checkpoint(complete)
    terminal["final_sha256"]="0"*64
    bad=(with_wrong/"host-capture-journal")
    bad.mkdir()
    for original in (complete/"host-capture-journal").iterdir():
        target=bad/original.name
        if target.name==Path(last_name).name:
            emit(target,json.dumps(terminal).encode())
        else:
            emit(target,original.read_bytes())
    code, result=inspector.inspect_report(with_wrong)
    require(code==1 and "does not match" in result["error"],"wrong terminal check accepted")
    require(hashlib.sha256((src/"host-capture-result.json").read_bytes()).hexdigest()==old_hash,
            "original owned archive unexpectedly changed")
    print("host-capture-recovery-cpu: old_final=14 committed_prefix=2 unknown=1 real_probe_launches=0")
    print("host-capture-recovery-cpu: altered_log_rejected=1 truncated_final_prefix=2 bare_final_incomplete=1 terminal_mismatch_rejected=1 gapped_generation_rejected=1 pending_ignored=1 mock_terminal=14")
    return 0


if __name__=="__main__":
    sys.exit(main())
