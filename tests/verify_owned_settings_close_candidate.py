"""Compare the ordinary Studio candidate after the active-install close fix.

Only pinned owned Qt probes run. A fresh workspace is used for every case and
the inert installation's reopen check runs in a separate process.
"""
import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

from verify_owned_candidate_host_quality import (ROOT, REPORTS, FORMAL_STUDIO, compilation,
    config, digest, pe, plain, read, rel, require, save_report, staged)
from verify_studio_launch_recovery import prepare
from verify_owned_counter_journey import QT


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--candidate",type=Path,
        default=REPORTS/"studio-candidate-build-20261221-settings-close-a1/IPAStudio.exe")
    parser.add_argument("--probe",type=Path,
        default=REPORTS/"studio-frames-build-20261221-active-final/StudioLaunchProbe.exe")
    parser.add_argument("--out",type=Path,required=True)
    a=parser.parse_args()
    out=a.out.absolute()
    require(out.parent==REPORTS and re.fullmatch("studio-settings-close-candidate-owned-[a-z0-9-]+",out.name),
            "fresh dedicated project report directory")
    for p in (ROOT,ROOT/".build",REPORTS):
        plain(p)
    out.mkdir(exist_ok=False)
    receipt=out/"result.json"
    result={"passed":False,"standard_artifacts_executed":False,"guest_executed":False,"checks":{}}
    save_report(receipt,result)
    try:
        candidate=staged(a.candidate,"studio-candidate-build-","IPAStudio.exe")
        probe=staged(a.probe,"studio-frames-build-","StudioLaunchProbe.exe")
        settings_ref=REPORTS/"studio-settings-candidate-owned-20261221-a2/result.json"
        previous=read(settings_ref)
        require(previous["passed"],"prior settings candidate was not verified")
        baseline_path=REPORTS/"studio-active-close-owned-20261221-before/result.json"
        after_path=REPORTS/"studio-active-close-owned-20261221-after/result.json"
        before,after=read(baseline_path),read(after_path)
        require(digest(probe)==after["probe_sha256"],"unrecognized no-guest probe")
        formal=previous["formal_unchanged"]
        require(config(candidate.parent/"CMakeCache.txt","CMAKE_BUILD_TYPE")=="Release" and
                config(candidate.parent/"CMakeCache.txt","IPA_STUDIO_LAUNCH_PROBE")=="OFF",
                "not a plain Release candidate")
        ordinary=pe(candidate)
        normal=compilation(candidate,"IPAStudio.dir",["src/studio/main.cpp","src/studio/settings.cpp",
                         "src/studio/run_feedback.cpp","src/studio/window.cpp"])
        old_studio=previous["static"]["new_standard_studio"]
        require(normal["src/studio/window.cpp"]==after["studio_source_sha256"] and
                normal["src/studio/window.cpp"]!=before["studio_source_sha256"] and
                normal["src/studio/settings.cpp"]==old_studio["normal_sources"]["src/studio/settings.cpp"] and
                normal["src/studio/run_feedback.cpp"]==old_studio["normal_sources"]["src/studio/run_feedback.cpp"],
                "unexpected source drift between the settings and close candidates")
        previous_native=previous["static"]["reused_standard_native"]
        require(ordinary["sha256"] not in (formal[FORMAL_STUDIO],old_studio["sha256"]) and
                digest(ROOT/previous_native["file"])==previous_native["sha256"],
                "candidate should be distinct while native build remains the same")
        ordinary["normal_sources"]=normal
        result["static"]={"final_standard_studio":ordinary,"prior_settings_candidate":old_studio,
                          "formal_studio":previous["static"]["formal_studio"],"native_reused":previous_native}
        result["references"]={"settings_candidate_gate":rel(settings_ref),"close_baseline":rel(baseline_path),
                              "close_fix":rel(after_path)}
        require({f:digest(ROOT/f) for f in formal}==formal,"retained formal binary changed")
        save_report(receipt,result)

        def run(label,argv,cwd,env):
            with (out/(label+".stdout")).open("xb") as stdout,(out/(label+".stderr")).open("xb") as stderr:
                job=subprocess.run(argv,cwd=cwd,env=env,stdout=stdout,stderr=stderr,timeout=105,
                  creationflags=subprocess.CREATE_NO_WINDOW|subprocess.IDLE_PRIORITY_CLASS)
            result["checks"][label]={"exit":job.returncode}
            save_report(receipt,result)
            require(job.returncode==0,f"{label} failed, see preserved logs")
        base={k:v for k,v in os.environ.items() if not k.upper().startswith(("QT_","IPA_"))}
        def prepare_case(label):
            case=out/label;case.mkdir()
            work,tmp,ipa=prepare(case)
            (work/"src").mkdir()
            shutil.copyfile(ROOT/"src/display_profiles.json",work/"src/display_profiles.json")
            env=base|{"QT_QPA_PLATFORM":"offscreen","QT_PLUGIN_PATH":str(QT/"plugins"),
                     "TEMP":str(tmp),"TMP":str(tmp),"PATH":str(QT/"bin")+os.pathsep+base["PATH"]}
            return work,ipa,env
        work,ipa,env=prepare_case("active")
        archive=digest(ipa)
        run("active-close",[probe,work,ipa,"--inspect-owned-active-import-close"],work,env)
        closed=read(work/"owned-active-import-close.json")
        run("fresh-reopen",[probe,work,ipa,"--inspect-owned-active-import-reopen"],work,env)
        reopened=read(work/"owned-active-import-reopen.json")
        require(closed==after["close"] and reopened==after["fresh_process"] and digest(ipa)==archive,
                "normal install or fresh-process reopen differs from expected")
        result["checks"]["active-close"].update(closed)
        result["checks"]["fresh-reopen"].update(reopened)
        result["baseline_close"]=before["close"]
        for name,mode,file in (("card","--observe-owned-settings-card","owned-settings-card.json"),
                                ("reveal","--inspect-owned-save-reveal","owned-save-reveal.json")):
            work,ipa,env=prepare_case(name)
            run(name,[probe,work,ipa,mode],work,env)
            got=read(work/file)
            require(got=={k:v for k,v in previous["checks"][name].items() if k!="exit"},f"{name} differs in final probe")
            result["checks"][name].update(got)

        tmp=out/"tmp";tmp.mkdir()
        env=base|{"TEMP":str(tmp),"TMP":str(tmp)}
        suffix=out.name.removeprefix("studio-settings-close-candidate-owned-")
        for scenario in ("queue-failure","close-keep","close-discard"):
            q=REPORTS/f"studio-search-owned-active-{scenario}-{suffix}"
            run(scenario,[sys.executable,"-B",ROOT/"tests/verify_studio_search.py","--probe",probe,
                          "--out",q,"--scenario",scenario],ROOT,env)
            r=read(q/"result.json")
            require(r["passed"] and r["scope"]=="owned_offscreen_studio_"+scenario,
                    "existing queue behavior changed")
            result["checks"][scenario]["evidence"]=rel(q/"result.json")
        video=REPORTS/f"studio-frames-owned-active-close-{suffix}"
        run("running-size",[sys.executable,"-B",ROOT/"tests/verify_owned_studio_frames.py","--probe",probe,
                           "--out",video,"--running-size"],ROOT,env)
        v=read(video/"result.json")
        earlier=read(ROOT/previous["checks"]["in-flight"]["evidence"])
        require(all(v[k]==earlier[k] for k in ("ui","captures","verified_bytes")),"current run or prior save changed")
        result["checks"]["running-size"].update({"bytes":v["verified_bytes"],"evidence":rel(video/"result.json")})

        require(digest(candidate)==ordinary["sha256"] and {f:digest(ROOT/f) for f in formal}==formal,
                "a static artifact changed")
        result["formal_unchanged"]=formal
        result["scope"]="Standard Studio and retained native identified without execution; pure offscreen Studio and inert fixture runs."
        result["passed"]=True
        save_report(receipt,result)
        print("PASS close/reopen, settings, and preserved import queue semantics. Studio SHA-256:",ordinary["sha256"])
    except Exception as error:
        result["failure"]=str(error)
        save_report(receipt,result)
        raise


if __name__=="__main__":
    main()
