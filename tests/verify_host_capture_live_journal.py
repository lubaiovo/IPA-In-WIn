#!/usr/bin/env python3
"""Observe the real synthetic host gate's running and committed journal."""
import argparse
from contextlib import ExitStack
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import time

ROOT=Path(__file__).resolve().parents[1]
sys.path.insert(0,str(ROOT/"scripts"/"dev"))
from inspect_host_capture import inspect_report, latest_checkpoint


def require(condition, detail):
    if not condition:
        raise ValueError(detail)


def sha(p):
    return hashlib.sha256(p.read_bytes()).hexdigest()


def exclusive(path, value):
    with path.open("x", encoding="utf-8") as out:
        json.dump(value,out,indent=2)
        out.write("\n")


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("s326_build_stage",type=Path)
    parser.add_argument("new_observation_dir",type=Path)
    args=parser.parse_args()
    reports=(ROOT/".build"/"reports").resolve()
    baseline=args.s326_build_stage.resolve()
    out=args.new_observation_dir.resolve()
    require(reports.is_relative_to(ROOT) and baseline.is_relative_to(reports) and
            out.is_relative_to(reports) and baseline.name=="s326-host-capture-gate" and not out.exists()
            and out.parent.is_dir() and out==args.new_observation_dir.absolute(), "expected the known stage and a new owned output")
    archived=baseline/"suite-run"
    saved=json.loads((baseline/"stage-verification.json").read_bytes())
    original=sha(archived/"host-capture-result.json")
    require(saved["stage"]=="s326" and original==saved["suite_result_sha256"],"historical archive does not match receipt")
    for relative,want in saved["binary_sha256"].items():
        p=(ROOT/relative).resolve()
        require(p.is_relative_to(baseline) and p.suffix==".exe" and sha(p)==want,"allowlisted CPU probe differs")
    require(inspect_report(archived)[0]==0,"historical complete suite no longer verifies")
    out.mkdir()
    live=out/"actual-default-owned-suite"
    launcher=(ROOT/"scripts"/"dev"/"verify_host_capture.py")
    require(launcher.resolve()==launcher and launcher.is_file(),"only the local allowlisted gate may be invoked")
    command=[sys.executable,"-B","-X","utf8",str(launcher),str(baseline),str(live)]
    witnessed=None
    held=None
    earlier_generation=None
    earlier_bytes=None
    timeout=time.monotonic()+120
    with (out/"gate.log").open("xb") as logfile, ExitStack() as keep_open:
        proc=subprocess.Popen(command,cwd=ROOT,stdout=logfile,stderr=subprocess.STDOUT)
        while proc.poll() is None:
            if (live/"host-capture-journal").is_dir():
                code,state=inspect_report(live)
                if (code==2 and state.get("verified_native_logs",0)>0 and state.get("unresolved") and
                        state["unresolved"].get("recorded_status")=="running" and proc.poll() is None):
                    if witnessed is None:
                        selected=latest_checkpoint(live)
                        if selected is not None and selected[0].get("status")=="running" and proc.poll() is None:
                            held=keep_open.enter_context((live/selected[2]).open("rb"))
                            earlier_bytes=held.read()
                            require(hashlib.sha256(earlier_bytes).hexdigest()==selected[1],
                                    "published generation changed while opening")
                            earlier_generation=selected[0]["generation"]
                            witnessed=state
                            exclusive(out/"observed-running-prefix.json",witnessed)
            require(time.monotonic()<timeout,"owned gate did not finish before monitor deadline; not terminated here")
            time.sleep(.02)
        require(proc.returncode==0,"owned gate exited unsuccessfully")
        latest=latest_checkpoint(live)
        require(held is not None and latest is not None and latest[0]["generation"]>earlier_generation,
                "new generations were not published while an old file was held open")
        held.seek(0)
        require(held.read()==earlier_bytes,"old held generation was rewritten")
    require(witnessed is not None,"no intermediate running-prefix observation; do not count as verified live evidence")
    code,now=inspect_report(live)
    require(code==0 and now["verified_native_logs"]==11 and now["verified_downstream_logs"]==3 and
            now["verified_artifacts"]==5,"the real emitted terminal evidence does not verify")
    final=(live/"host-capture-result.json").read_bytes()
    terminal,_,_=latest_checkpoint(live)
    require(terminal["final_sha256"]==hashlib.sha256(final).hexdigest() and
            terminal["owned_hidden_placement_requested"] is False,"terminal claim or window setting not correct")
    require(sha(archived/"host-capture-result.json")==original,"historical report changed")
    exclusive(out/"observation.json",{"witness":witnessed,"terminal":now,
              "actual_owned_native":11,"actual_downstream_python":3,"gate_processes":1,
              "held_generation":earlier_generation,"terminal_generation":terminal["generation"],
              "held_generation_unchanged":True,
              "final_sha256":terminal["final_sha256"],"historical_s326_sha256":original})
    print("host-capture-journal-live: native=11 offline=3 archived_files=5 private_windows=0")
    print(f"host-capture-journal-live: witnessed_running=1 completed_prefix_at_observation={witnessed['verified_native_logs']} terminal_matches=1 older_read_handle_stayed_open=1")
    return 0


if __name__=="__main__":
    try:
        sys.exit(main())
    except (OSError,KeyError,ValueError,TypeError) as error:
        print(f"host-capture-journal-live: {error}",file=sys.stderr)
        sys.exit(1)
