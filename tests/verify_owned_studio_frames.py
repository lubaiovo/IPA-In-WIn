"""Studio offscreen host frame gate; its child never loads an IPA or a device."""
import argparse
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess

from verify_studio_launch_recovery import prepare
from verify_owned_counter_journey import ROOT, QT, REPORTS, digest, no_reparse, require, write_json


def check_bmp(path, w, h, seed):
    no_reparse(path)
    data = path.read_bytes()
    size = w * h * 4
    require(struct.unpack_from("<2sIHHI", data) == (b"BM", 54+size, 0, 0, 54), "BMP file header")
    require(struct.unpack_from("<IiiHHII", data, 14) == (40, w, -h, 1, 32, 0, size), "BMP extent or format")
    require(len(data) == 54 + size, "frame byte count")
    for y in range(h):
        row = bytearray()
        for x in range(w):
            row.extend(((seed*3+x+y*11)%251, (seed*2+x*7+y)%251, (seed+x*3+y*5)%251, 255))
        start = 54 + y*w*4
        require(row == data[start:start+w*4], f"host pixel content differed at row {y}")
    return {"width":w, "height":h, "verified_bytes":size, "sha256":digest(path)}


def run(probe, out, live=False):
    require(os.name == "nt", "Windows offscreen fixture")
    require(out.parent == REPORTS and out.name.startswith("studio-frames-owned-") and
            probe.parent.parent == REPORTS and probe.parent.name.startswith("studio-frames-build-") and
            probe.name == "StudioLaunchProbe.exe", "use the offscreen probe and a fresh project report directory")
    stub = probe.with_name("StudioOwnedFrameStub.exe")
    for p in (ROOT, ROOT/".build", REPORTS, probe.parent, probe, stub):
        no_reparse(p)
    out.mkdir(exist_ok=False)
    work, tmp, ipa = prepare(out)
    (work/"src").mkdir()
    shutil.copyfile(ROOT/"src/display_profiles.json",work/"src/display_profiles.json")
    original = digest(ipa)
    env = {k:v for k,v in os.environ.items() if not k.upper().startswith(("QT_", "IPA_"))}
    env.update(QT_QPA_PLATFORM="offscreen", QT_PLUGIN_PATH=str(QT/"plugins"), TEMP=str(tmp), TMP=str(tmp))
    env["PATH"] = str(QT/"bin") + os.pathsep + env["PATH"]
    with (out/"offscreen.log").open("xb") as f:
        mode = "--inspect-owned-frame-running-size" if live else "--inspect-owned-frame-lifecycle"
        result = subprocess.run([probe,work,ipa,mode],cwd=work,
                                env=env,stdout=f,stderr=subprocess.STDOUT,timeout=55,
                                creationflags=subprocess.CREATE_NO_WINDOW)
    require(result.returncode==0, f"offscreen Studio did not complete (exit {result.returncode})")
    ui=json.loads((work/"owned-frame-lifecycle.json").read_bytes())
    require(ui["platform"]=="offscreen" and ui["guest_started"] is False and ui["physical_present"] is False,
            "not the expected pure offscreen test")
    first = "live-first" if live else "first"
    require([r["phase"] for r in ui["rows"]]==[first,"ordinary-error","resized"],"process order")
    if live:
        save = work/"isolated-state"
        require(ui["same_studio_for_next_launch"] and ui["save_marker_unchanged"] and
                [p.name for p in save.iterdir()]==["owned-save.txt"] and
                (save/"owned-save.txt").read_bytes()==b"owned save marker\n", "fixture save location or bytes changed")
    build=work/".build"
    logs=work/"app"/"logs"
    captures=build/"owned-frame-session"
    require(not any((build/p).exists() for p in ("native-guest","dyld-cache","native/Release/ipa-runner.exe")),
            "unexpected guest components")
    frames={}
    bytes_total=0
    for row in ui["rows"]:
        phase=row["phase"]
        dir=captures/phase
        no_reparse(dir)
        stdout=(logs/f"owned-frame-{phase}.out").read_text(encoding="ascii")
        stderr=(logs/f"owned-frame-{phase}.log").read_text(encoding="ascii")
        if phase=="ordinary-error":
            require(row["frames"]==0 and row["ordinary_error"] and not any(dir.iterdir()) and
                    not stdout and stderr.strip()=="Owned fixture: preview manifest file could not be opened.",
                    "ordinary error was not isolated from frame output")
            continue
        w,h,seed=(778,546,91) if phase=="resized" else (514,682,17)
        during=phase=="live-first"
        require(row["width"]==w and row["height"]==h and row["exit_signals"]==1 and row["normal_close"] and
                row["frames"]==(3 if during else 2) and not stderr,"wrong frame count or close notification")
        records=stdout.splitlines()
        require(len(records)==2 and records[0]=="[frame-first] source=UIWindow runner_start_to_accept_us=600 present_work_us=47"
                and records[1].startswith("[frame-summary] source=UIWindow ")
                and (("intervals=2 " in records[1] and "max_us=8467 " in records[1]) if during else
                     ("intervals=1 " in records[1] and "max_us=16667 " in records[1])),
                "first-frame/tail acceptance telemetry differed")
        names={"first.bmp","ready","stop","last.bmp"}
        if during:
            names.update(("size-saved","during-ready","during.bmp"))
            require(row["same_child_during_resize"] and row["state_unchanged_during_resize"], "edit affected in-flight state")
        require({p.name for p in dir.iterdir()}==names,"stale or surplus output")
        f=check_bmp(dir/"first.bmp",w,h,seed)
        l=check_bmp(dir/"last.bmp",w,h,seed+11)
        frames[phase]={"first":f,"last":l}
        if during:
            frames[phase]["after_saved_setting"]=check_bmp(dir/"during.bmp",w,h,seed+5)
        bytes_total+=sum(v["verified_bytes"] for v in frames[phase].values())
    require(len({f["sha256"] for items in frames.values() for f in items.values()})==(5 if live else 4),"stale session pixels")
    require(original==digest(ipa),"owned inert package changed")
    return {"ui":ui,"captures":frames,"verified_bytes":bytes_total,"probe_sha256":digest(probe),
            "stub_sha256":digest(stub),"scope":"Real Studio QProcess monitoring, real display parser/FrameSummary and BMP writer; only the host child generated synthetic pixels."}


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("--probe",type=Path,required=True)
    p.add_argument("--out",type=Path,required=True)
    p.add_argument("--running-size",action="store_true")
    a=p.parse_args()
    out,probe=a.out.absolute(),a.probe.absolute()
    report=run(probe,out,a.running_size)
    write_json(out/"result.json",report)
    print(f"PASS offscreen launch, ordinary error and resized reopen: {report['verified_bytes']} exact synthetic pixel bytes")


if __name__=="__main__":
    main()
