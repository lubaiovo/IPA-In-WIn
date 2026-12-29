"""Exercise two owned Windows child programs and normal offscreen Studio selection."""
import argparse
import json
import os
from pathlib import Path
import plistlib
import subprocess
from zipfile import ZIP_DEFLATED, ZipFile, ZipInfo

from verify_owned_counter_journey import ROOT, QT, REPORTS, digest, no_reparse, require, write_json

ALPHA = "dev.ipaworkbench.multilaunch.alpha"
BETA = "dev.ipaworkbench.multilaunch.beta"


def run_case(probe, target, same_title, expect):
    target.mkdir()
    workspace, temp = target/"library", target/"tmp"
    (workspace/"app"/"apps").mkdir(parents=True)
    (workspace/".studio-launch-fixture").touch()
    temp.mkdir()
    files=[]
    for key,ident in (("alpha",ALPHA),("beta",BETA)):
        dest=target/f"Owned-{key}.ipa"
        title="Owned Twins" if same_title else ("Owned Alpha" if ident==ALPHA else "Owned Beta")
        contents={"Info.plist":plistlib.dumps(dict(CFBundleIdentifier=ident,CFBundleDisplayName=title,
                   CFBundleExecutable="Inert",CFBundlePackageType="APPL",CFBundleShortVersionString="1.0",
                   CFBundleSupportedPlatforms=["iPhoneOS"],CFBundleVersion="1")),
                  "Inert":b"Owned text-only metadata fixture. No executable guest contents.\n"}
        with ZipFile(dest,"x",ZIP_DEFLATED) as z:
            for leaf,data in contents.items():
                z.writestr(ZipInfo("Payload/OwnedMultiLaunch.app/"+leaf,(2024,1,2,3,4,6)),
                           data,compress_type=ZIP_DEFLATED)
        files.append(dest)
    inputs={p.name:digest(p) for p in files}
    env={k:v for k,v in os.environ.items() if not k.upper().startswith(("IPA_","QT_"))}
    env.update(QT_QPA_PLATFORM="offscreen",QT_PLUGIN_PATH=str(QT/"plugins"),TEMP=str(temp),TMP=str(temp))
    env["PATH"]=str(QT/"bin")+os.pathsep+env["PATH"]
    with (target/"studio.log").open("xb") as log:
        proc=subprocess.run([str(probe),str(workspace),str(files[0]),"--inspect-multi-launch",str(files[1])],
                             cwd=workspace,env=env,stdout=log,stderr=subprocess.STDOUT,timeout=65,
                             creationflags=subprocess.CREATE_NO_WINDOW)
    require(proc.returncode==0,f"{target.name}: Qt probe failed with {proc.returncode}; see studio.log")
    evidence=json.loads((workspace/"owned-multi-launch.json").read_bytes())
    require(evidence["same_display_name"]==same_title and evidence["guest_started"] is False
            and evidence["busy_activation_blocked"] and evidence["overlapping_runs"],"invalid recovery fixture state")
    require(evidence["error_for_alpha"]==(same_title and expect=="fixed"),"wrong duplicate-display-name attribution")
    require((ALPHA in evidence["error_heading"])==(same_title and expect=="fixed")
            and BETA not in evidence["error_heading"],"error heading incorrectly disclosed the other fixture")
    require(evidence["recents"]==[BETA,ALPHA],"history mixed apps")
    rows=evidence["attempts"]
    require([(r["id"],r["exit"],r["completions"]) for r in rows]==[(ALPHA,42,1),(BETA,0,1),(ALPHA,0,1),(BETA,0,1)],
            "independent child results changed")
    require({r["program"] for r in rows}=={"StudioOwnedRunnerStub.exe","StudioOwnedRunnerStubPeer.exe"},
            "both owned child program paths were not used")
    require("preview-data.bin is missing." in (workspace/"app"/"logs"/"alpha-1.log").read_text(),
            "ordinary failed child did not produce its own log")
    for log in ("beta-1","alpha-2","beta-2"):
        require(json.loads((workspace/"app"/"logs"/(log+".json")).read_bytes())["fixture"]=="no guest",
                "successful test child did not produce its own receipt")
    require(inputs=={p.name:digest(p) for p in files} and not (workspace/"launch.json").exists()
            and not (workspace/".build"/"native-guest").exists(),"fixture files changed or guest runner was used")
    evidence["input_sha256"]=inputs
    return evidence


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("--probe",type=Path,required=True)
    p.add_argument("--out",type=Path,required=True)
    p.add_argument("--expect",choices=("baseline","fixed"),required=True)
    a=p.parse_args()
    require(os.name=="nt","Windows Studio fixture")
    probe,out=a.probe.absolute(),a.out.absolute()
    require(probe.name=="StudioLaunchProbe.exe" and probe.is_relative_to(REPORTS) and out.parent==REPORTS
            and out.name.startswith("studio-multilaunch-owned-"),"use a staged probe and new multi-launch report")
    for p in (ROOT,ROOT/".build",REPORTS,probe):
        no_reparse(p)
    for p in probe.parents:
        if p==REPORTS:
            break
        no_reparse(p)
    stubs={}
    for name in ("StudioOwnedRunnerStub.exe","StudioOwnedRunnerStubPeer.exe"):
        p=probe.with_name(name)
        no_reparse(p)
        require(p.is_file(),"missing staged child fixture")
        stubs[name]=digest(p)
    out.mkdir(exist_ok=False)
    cases={n:run_case(probe,out/n,same,a.expect) for n,same in (("distinct",False),("twins",True))}
    write_json(out/"result.json",dict(scope="owned_studio_multi_launch",passed=True,guest_started=False,
               expect=a.expect,probe_sha256=digest(probe),stubs=stubs,cases=cases))
    print(f"{a.expect}: eight native child exits, no duplicates or crossed busy state; same-name attribution={cases['twins']['error_for_alpha']}")


if __name__=="__main__":
    main()
