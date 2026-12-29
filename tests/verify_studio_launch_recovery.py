"""Verify isolated Studio launch feedback with an inert imported package and owned Windows stub."""
import argparse
import json
import os
from pathlib import Path
import plistlib
import subprocess
from zipfile import ZIP_DEFLATED, ZipFile, ZipInfo

from verify_owned_counter_journey import ROOT, QT, REPORTS, digest, no_reparse, require, write_json

PLAIN = "Owned fixture: preview-data.bin is missing."
KNOWN = "ipa-runner: Owned fixture: preview renderer unavailable."
STRUCTURED = "Owned fixture: preview configuration could not be loaded."
EXPECTED = ("structured", "recognized", "plain", "silent", "success")


def prepare(out):
    workspace, tmp = out/"library", out/"tmp"
    (workspace/"app"/"apps").mkdir(parents=True)
    (workspace/".studio-launch-fixture").touch()
    tmp.mkdir()
    pkg = out/"Owned Launch.ipa"
    info = dict(CFBundleIdentifier="dev.ipaworkbench.ownedlaunch", CFBundleExecutable="InertOwnedFixture",
                CFBundleDisplayName="Owned Launch Fixture", CFBundlePackageType="APPL",
                CFBundleShortVersionString="1.0", CFBundleVersion="1", CFBundleSupportedPlatforms=["iPhoneOS"])
    entries = {
        "Info.plist": plistlib.dumps(info),
        "InertOwnedFixture": b"Fixture payload is deliberately an inert text file. No executable code or guest.\n",
    }
    with ZipFile(pkg,"x",ZIP_DEFLATED) as z:
        for name,content in entries.items():
            z.writestr(ZipInfo("Payload/Owned Launch.app/"+name,(2024,1,2,3,4,6)),
                       content, compress_type=ZIP_DEFLATED)
    return workspace,tmp,pkg


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("--probe", type=Path, required=True)
    p.add_argument("--out", type=Path, required=True)
    p.add_argument("--expect", choices=("baseline","fixed"), required=True)
    a=p.parse_args()
    require(os.name=="nt","Windows Studio fixture")
    probe,out=a.probe.absolute(),a.out.absolute()
    require(out.parent==REPORTS and out.name.startswith("studio-recovery-owned-") and
            probe.name=="StudioLaunchProbe.exe" and probe.is_relative_to(REPORTS),
            "use isolated StudioLaunchProbe and a new recovery output directory")
    for path in (ROOT,ROOT/".build",REPORTS,probe):
        no_reparse(path)
    for path in probe.parents:
        if path==REPORTS:
            break
        no_reparse(path)
    stub=probe.with_name("StudioOwnedRunnerStub.exe")
    no_reparse(stub)
    stub_hash = digest(stub)
    out.mkdir(exist_ok=False)
    workspace,tmp,pkg=prepare(out)
    old_digest=digest(pkg)
    env={k:v for k,v in os.environ.items() if not k.upper().startswith(("IPA_","QT_"))}
    env.update(QT_QPA_PLATFORM="offscreen",QT_PLUGIN_PATH=str(QT/"plugins"),TEMP=str(tmp),TMP=str(tmp))
    env["PATH"]=str(QT/"bin")+os.pathsep+env["PATH"]
    with (out/"studio-launch-recovery.log").open("xb") as log:
        process=subprocess.run([str(probe),str(workspace),str(pkg),"--inspect-launch-recovery"],cwd=workspace,
                               env=env,stdout=log,stderr=subprocess.STDOUT,timeout=60,
                               creationflags=subprocess.CREATE_NO_WINDOW)
    require(process.returncode==0,f"Studio recovery probe failed with {process.returncode}")
    rows=json.loads((workspace/"owned-launch-recovery.json").read_bytes())
    require(rows["guest_started"] is False and digest(pkg)==old_digest and digest(stub)==stub_hash,
            "fixture integrity or no-guest check")
    require(rows["missing_runtime"] and "Owned Launch Fixture" in rows["failed_to_start"],"startup errors not reported")
    for key in EXPECTED:
        row=rows[key]
        success=key=="success"
        require(row["signals"]==1 and row["dialogs"]==int(not success) and row["exit"]==(0 if success else 42)
                and row["busy_seen"] and row["retry_available"],f"{key}: process/UI transition did not resolve")
        if not success:
            require(row["displayed_exit_code"]==42,f"{key}: failure context incomplete")
    require(KNOWN in rows["recognized"]["message"] and "cleanup finished" not in rows["recognized"]["message"],
            "ordinary known log reason lost its precedence")
    require(STRUCTURED in rows["structured"]["message"] and "lower-priority" not in rows["structured"]["message"],
            "structured reason lost its precedence")
    require(rows["silent"]["message"] != rows["plain"]["message"] if a.expect=="fixed"
            else rows["silent"]["message"] == rows["plain"]["message"],"unexpected unstructured reason behavior")
    require((PLAIN in rows["plain"]["message"])==(a.expect=="fixed"),"plain stderr reason result differs")
    for kind,line in (("structured",b"lower-priority"),("recognized",b"cleanup finished"),("plain",PLAIN.encode("ascii"))):
        log=workspace/"app"/"logs"/f"owned-{kind}.log"
        require(line in log.read_bytes(),"child stderr did not reach its private log")
    require(not (workspace/".build"/"native-guest").exists() and
            not (workspace/".build"/"dyld-cache").exists(), "unexpected guest assets")
    outcome=dict(scope="owned_windows_child_studio_launch_recovery",passed=True,expect=a.expect,
                 guest_started=False,probe_sha256=digest(probe),stub_sha256=stub_hash,ipa_sha256=old_digest,
                 surfaced_plain_reason=a.expect=="fixed",cases=rows)
    write_json(out/"result.json",outcome)
    print(f"{a.expect}: preflight, failed spawn, four normal error exits and a successful same-app retry")
    print(f"{a.expect}: plain stderr reason visible={outcome['surfaced_plain_reason']}; original log retained; no guest")
    return 0


if __name__=="__main__":
    raise SystemExit(main())
