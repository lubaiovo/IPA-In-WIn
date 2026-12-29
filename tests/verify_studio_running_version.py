"""Two installed versions of one identity; actual UI and owned no-guest Windows children."""
import argparse
import json
import os
from pathlib import Path
import plistlib
import subprocess
from zipfile import ZIP_DEFLATED, ZipFile, ZipInfo

from verify_owned_counter_journey import ROOT, QT, REPORTS, digest, no_reparse, require, write_json


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("--probe",type=Path,required=True)
    p.add_argument("--out",type=Path,required=True)
    p.add_argument("--expect",choices=("baseline","fixed"),required=True)
    a=p.parse_args()
    require(os.name=="nt","Windows Studio fixture")
    probe,out=a.probe.absolute(),a.out.absolute()
    require(probe.name=="StudioLaunchProbe.exe" and probe.is_relative_to(REPORTS) and out.parent==REPORTS
            and out.name.startswith("studio-versions-owned-"),"use a staged probe and new version report")
    for path in (ROOT,ROOT/".build",REPORTS,probe):
        no_reparse(path)
    for path in probe.parents:
        if path==REPORTS:
            break
        no_reparse(path)
    stubs={}
    for name in ("StudioOwnedRunnerStub.exe","StudioOwnedRunnerStubPeer.exe"):
        q=probe.with_name(name)
        no_reparse(q)
        stubs[name]=digest(q)
    out.mkdir(exist_ok=False)
    workspace,temp=out/"library",out/"tmp"
    (workspace/"app"/"apps").mkdir(parents=True)
    (workspace/".studio-launch-fixture").touch()
    temp.mkdir()
    store=workspace/"app"/"owned-unchanged-save"
    store.mkdir()
    source=store/"owned-save.txt"
    source.write_bytes(b"Original owned save state retained for both versions.\n")
    save_sha=digest(source)
    write_json(workspace/"app"/"studio.json",dict(deviceState=store.as_posix(),network=False))
    inputs=[]
    originals={}
    for idx in (1,2):
        v=f"{idx}.0"
        pkg=out/f"Owned-v{idx}.ipa"
        meta=dict(CFBundleIdentifier="dev.ipaworkbench.runningversion",CFBundleDisplayName="Owned Versions",
                  CFBundleExecutable="Inert",CFBundlePackageType="APPL",CFBundleVersion=str(idx),
                  CFBundleShortVersionString=v,CFBundleSupportedPlatforms=["iPhoneOS"])
        values={"Info.plist":plistlib.dumps(meta),"Inert":f"Inert fixture for version {v}, not executable.\n".encode()}
        originals[pkg.stem]=values
        with ZipFile(pkg,"x",ZIP_DEFLATED) as z:
            for leaf,data in values.items():
                z.writestr(ZipInfo("Payload/OwnedVersions.app/"+leaf,(2024,1,2,3,4,6)),
                           data,compress_type=ZIP_DEFLATED)
        inputs.append(pkg)
    archived={p.name:digest(p) for p in inputs}
    env={k:v for k,v in os.environ.items() if not k.upper().startswith(("IPA_","QT_"))}
    env.update(QT_QPA_PLATFORM="offscreen",QT_PLUGIN_PATH=str(QT/"plugins"),TEMP=str(temp),TMP=str(temp))
    env["PATH"]=str(QT/"bin")+os.pathsep+env["PATH"]
    with (out/"studio.log").open("xb") as log:
        proc=subprocess.run([str(probe),str(workspace),str(inputs[0]),"--inspect-running-version",str(inputs[1])],
                             cwd=workspace,env=env,stdout=log,stderr=subprocess.STDOUT,timeout=55,
                             creationflags=subprocess.CREATE_NO_WINDOW)
    require(proc.returncode==0,f"Qt probe failed with {proc.returncode}; see studio.log")
    r=json.loads((workspace/"owned-running-version.json").read_bytes())
    require(r["guest_started"] is False and r["exit_codes"]==[42,0] and r["blocked_activations"]==2,
            "mutual exclusion or isolated exit routing failed")
    require([z["version"] for z in r["launches"]]==["1.0","2.0"] and all(x["restored_device"] for x in r["launches"]),
            "different version or save used at actual launch entry")
    require([z["program"] for z in r["launches"]]==["StudioOwnedRunnerStub.exe","StudioOwnedRunnerStubPeer.exe"],
            "version stubs were not distinct")
    phases=[("1.0","1.0"),("2.0","1.0"),("2.0",""),("2.0","2.0"),("1.0","2.0"),("1.0","")]
    rows=r["observations"]
    require([(z["selected"],z["running"]) for z in rows]==phases,"missing same-app version observation")
    for row,(chosen,running) in zip(rows,phases):
        alternate=bool(running) and chosen!=running
        require(row["enabled"]== (not running),"busy rule was weakened or not released")
        if a.expect=="fixed":
            require(row["dot_v1"]==(running=="1.0") and row["dot_v2"]==(running=="2.0"),"wrong version has running dot")
            require(bool(row["note"])==alternate,"version notice appeared on wrong install or stayed stale")
            if alternate:
                require(f"版本 {running}" in row["note"] and row["tip"]==row["note"] and "另一版本" in row["button"],
                        "visible note did not identify the actual live version")
        else:
            require(row["dot_v1"]==bool(running) and row["dot_v2"]==bool(running) and not row["note"],
                    "old two-dot ambiguity not reproduced")
            if alternate:
                require("正在运行" in row["button"] and running not in row["tip"],"unexpected old version hint")
    require(("1.0" in r["error_heading"])==(a.expect=="fixed") and "2.0" not in r["error_heading"]
            and "preview-data.bin is missing." in r["reason"],"version attribution or prior ordinary reason changed")
    require({q.name:digest(q) for q in inputs}==archived and digest(source)==save_sha and
            not (workspace/"launch.json").exists() and not (workspace/".build"/"native-guest").exists(),
            "source, save or no-guest invariant failed")
    for stem,files in originals.items():
        for name,data in files.items():
            require((workspace/"app"/"installed"/"apps"/stem/"OwnedVersions.app"/name).read_bytes()==data,
                    "installed version unexpectedly changed")
    write_json(out/"result.json",dict(scope="owned_studio_running_version",passed=True,guest_started=False,
               expect=a.expect,stubs=stubs,input_sha256=archived,probe_sha256=digest(probe),
               original_save_sha256=save_sha,observed=r))
    print(f"{a.expect}: 2 versions, 2 blocked duplicate activations, exits 42 / 0; precise live-version label={a.expect=='fixed'}")


if __name__=="__main__":
    main()
