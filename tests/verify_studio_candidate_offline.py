"""Run the owned offscreen Studio regression group; never execute the ordinary candidate."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import sys

from verify_owned_counter_journey import ROOT, REPORTS, digest, no_reparse, require, write_json

FIXED = ("--expect", "fixed")
CHECKS = (
    ("install-manifest", "verify_studio_install_manifest.py", "studio-manifest-owned-", ()),
    ("import-conflicts", "verify_studio_import_conflicts.py", "studio-conflicts-owned-", ()),
    ("search", "verify_studio_search.py", "studio-search-owned-", ("--scenario", "search")),
    ("queue", "verify_studio_search.py", "studio-search-owned-", ("--scenario", "queue")),
    ("queue-failure", "verify_studio_search.py", "studio-search-owned-", ("--scenario", "queue-failure")),
    ("close-keep", "verify_studio_search.py", "studio-search-owned-", ("--scenario", "close-keep")),
    ("close-discard", "verify_studio_search.py", "studio-search-owned-", ("--scenario", "close-discard")),
    ("failure-list", "verify_studio_search.py", "studio-search-owned-", ("--scenario", "failure-list")),
    ("launch-recovery", "verify_studio_launch_recovery.py", "studio-recovery-owned-", FIXED),
    ("two-apps", "verify_studio_multi_launch.py", "studio-multilaunch-owned-", FIXED),
    ("running-version", "verify_studio_running_version.py", "studio-versions-owned-", FIXED),
    ("display", "verify_studio_display_settings.py", "studio-display-owned-", FIXED),
    ("orientation", "verify_studio_orientation_notice.py", "studio-orientation-owned-", FIXED),
    ("artwork", "verify_studio_artwork.py", "studio-icons-owned-", FIXED),
)


def staged(path, file):
    require(path.name==file and path.is_file() and path.is_relative_to(REPORTS), "unexpected staged executable")
    for p in (*path.parents, path):
        if p.is_relative_to(REPORTS):
            no_reparse(p)


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("--probe",type=Path,required=True)
    p.add_argument("--candidate",type=Path,required=True)
    p.add_argument("--out",type=Path,required=True)
    a=p.parse_args()
    require(os.name=="nt","Windows Studio offline regression")
    probe,candidate,out=(p.absolute() for p in (a.probe,a.candidate,a.out))
    for q in (ROOT,ROOT/".build",REPORTS,ROOT/"tests"):
        no_reparse(q)
    staged(probe,"StudioLaunchProbe.exe")
    staged(candidate,"IPAStudio.exe")
    require(probe.parent!=candidate.parent and candidate.parent.name.startswith("studio-candidate-build-"),
            "ordinary candidate must be isolated from the probes")
    for name in ("StudioOwnedRunnerStub.exe","StudioOwnedRunnerStubPeer.exe","DisplaySettingsFileProbe.exe"):
        staged(probe.with_name(name),name)
    cache=candidate.parent/"CMakeCache.txt"
    no_reparse(cache)
    require("IPA_STUDIO_LAUNCH_PROBE:BOOL=OFF" in cache.read_text(encoding="utf-8") and
            not candidate.with_name("StudioOwnedRunnerStub.exe").exists(),"not a normal Studio candidate build")
    prefix="studio-candidate-owned-"
    require(out.parent==REPORTS and out.name.startswith(prefix) and
            re.fullmatch(r"[A-Za-z0-9-]{1,44}",out.name[len(prefix):]),"use a fresh candidate report directory")
    formal_stage=REPORTS/"s401-audio-raw-subnormal-telemetry"/"stage-verification.json"
    no_reparse(formal_stage.parent)
    no_reparse(formal_stage)
    pinned=json.loads(formal_stage.read_bytes())["formal_s194n_unchanged"]
    formal=lambda:{rel:digest(ROOT/rel) for rel in pinned}
    formal_before=formal()
    require(formal_before==pinned,"recorded formal release files do not match")
    before_hashes={"probe":digest(probe),"ordinary_candidate":digest(candidate)}
    out.mkdir(exist_ok=False)
    scratch=out/"tmp"
    scratch.mkdir()
    fixtures={name:REPORTS/(case_prefix+out.name[len(prefix):]+"-"+name)
              for name,_,case_prefix,_ in CHECKS}
    require(not any(q.exists() for q in fixtures.values()),"a child report directory already exists")
    result=dict(scope="owned_offscreen_studio_candidate_regression",passed=False,planned=len(CHECKS),checks=[],
                builds=before_hashes,ordinary_candidate_executed=False,guest_started=False,
                comparisons=dict(formal_studio_sha256=formal_before["app/IPAStudio/IPAStudio.exe"],
                                 ordinary_candidate_differs=before_hashes["ordinary_candidate"]!=formal_before["app/IPAStudio/IPAStudio.exe"],
                                 note="source-built ordinary candidate differs from retained release; only test-mode probe was exercised"))
    receipt=out/"result.json"
    def checkpoint():
        tmp=receipt.with_suffix(".json.tmp")
        write_json(tmp,result)
        tmp.replace(receipt)
    env={k:v for k,v in os.environ.items() if not k.upper().startswith(("IPA_","QT_"))}
    env.update(TEMP=str(scratch),TMP=str(scratch),TMPDIR=str(scratch))
    for name,script,_,args in CHECKS:
        dest=fixtures[name]
        log=out/(name+".log")
        result["pending"]=name
        checkpoint()
        try:
            with log.open("xb") as stream:
                r=subprocess.run([sys.executable,"-B",str(ROOT/"tests"/script),"--probe",str(probe),
                                  "--out",str(dest),*args],cwd=ROOT,env=env,stdout=stream,
                                 stderr=subprocess.STDOUT,creationflags=subprocess.CREATE_NO_WINDOW,timeout=100)
            code=r.returncode
        except subprocess.TimeoutExpired:
            code=None
        evidence=dest/"result.json"
        if evidence.is_file():
            no_reparse(dest)
            no_reparse(evidence)
        child=json.loads(evidence.read_bytes()) if evidence.is_file() else {}
        passed=(code==0 and child.get("passed") is True and not child.get("guest_started") and
                child.get("probe_sha256")==before_hashes["probe"])
        result["checks"].append(dict(name=name,passed=passed,exit=code,report=dest.name+"/result.json",
                                     log_sha256=digest(log),report_sha256=digest(evidence) if evidence.is_file() else None))
        result["pending"]=None
        checkpoint()
        print(f"{name}: {'PASS' if passed else 'FAIL'}",flush=True)
    result["formal_unchanged"]=formal()==formal_before
    result["candidate_unchanged"]=digest(candidate)==before_hashes["ordinary_candidate"] and digest(probe)==before_hashes["probe"]
    result["passed"]=result["formal_unchanged"] and result["candidate_unchanged"] and all(c["passed"] for c in result["checks"])
    checkpoint()
    print(f"{sum(c['passed'] for c in result['checks'])}/{len(CHECKS)} isolated candidate checks passed; no guest or release execution")
    return 0 if result["passed"] else 1


if __name__=="__main__":
    raise SystemExit(main())
