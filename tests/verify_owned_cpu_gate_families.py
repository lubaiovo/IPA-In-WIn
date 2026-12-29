#!/usr/bin/env python3
"""Read-only verify both named archives and wrong-family rejections."""
import json
from pathlib import Path
import sys

root=Path(__file__).resolve().parents[1]
sys.path.insert(0,str(root/"scripts"/"dev"))
import verify_owned_overlay_cpu as core
from verify_owned_audio_telemetry_cpu import AUDIO

def run():
    if len(sys.argv)!=3:
        raise ValueError("expected prior overlay and new audio evidence")
    old,new=(core.confined(Path(x),core.reports_dir()) for x in sys.argv[1:])
    code,a=core.inspect(old)
    if code!=0 or a["verified"]!=8 or a["events"]!=17:
        raise ValueError("prior overlay evidence changed")
    code,b=core.inspect(new,suite=AUDIO)
    if code!=0 or b["verified"]!=6 or b["events"]!=13:
        raise ValueError("new audio evidence incomplete")
    bad=0
    for path,kind in ((old,AUDIO),(new,core.OVERLAY)):
        try:
            core.inspect(path,suite=kind)
        except ValueError:
            bad+=1
    if bad!=2:
        raise ValueError("archive misclassified as another fixed CPU family")
    inv=json.loads((new/"inventory.json").read_bytes())
    commands=(new/"target-graph.log").read_bytes().splitlines()
    if len({r["program_sha256"] for r in inv["inputs"]})!=6:
        raise ValueError("archive duplicated an audio mode executable")
    controls=((b"audio-cycle-levels-scalar-cpu-probe.dir",b"-DIPA_AUDIO_LEVELS_FORCE_SCALAR=1"),
              (b"audio-levels-dispatch-cpu-probe.dir",b"-DIPA_AUDIO_LEVELS_ROUTE_TEST_COUNTS=1"))
    for target,mark in controls:
        abuse=[]
        cut=0
        for line in commands:
            if target in line and b"-c " in line and mark in line:
                line=line.replace(mark,b"",1)
                cut+=1
            abuse.append(line)
        if cut!=1:
            raise ValueError("missing a graph control fixture")
        try:
            core.validate_graph(b"\n".join(abuse),inv["suffix"],AUDIO)
        except ValueError:
            bad+=1
    if bad!=4:
        raise ValueError("accepted mismatched audio compilation evidence")
    print("owned-CPU family check: overlay=8 audio=6 wrong_family_rejected=2 wrong_macro_rejected=2 native_replays=0")
    return 0

if __name__=="__main__":
    try:
        sys.exit(run())
    except (OSError,ValueError,KeyError,TypeError) as e:
        print(json.dumps({"error":str(e)}),file=sys.stderr)
        sys.exit(1)
