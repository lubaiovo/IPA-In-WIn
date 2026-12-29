"""Check normal Studio candidate metadata and run only pinned owned offscreen fixtures."""
import argparse
import json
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
        default=REPORTS/"studio-candidate-build-20261221-settings-a1/IPAStudio.exe")
    parser.add_argument("--probe",type=Path,
        default=REPORTS/"studio-frames-build-20261221-settings-final2/StudioLaunchProbe.exe")
    parser.add_argument("--out",type=Path,required=True)
    args=parser.parse_args()
    out=args.out.absolute()
    require(out.parent==REPORTS and re.fullmatch("studio-settings-candidate-owned-[a-z0-9-]+",out.name),
            "fresh project report directory required")
    for p in (ROOT,ROOT/".build",REPORTS):
        plain(p)
    out.mkdir(exist_ok=False)
    report={"passed":False,"standard_artifacts_executed":False,"guest_executed":False,"checks":{},
            "scope":"Static Release Studio and retained native identity; separate owned Qt fixture gate."}
    receipt=out/"result.json"
    save_report(receipt,report)

    try:
        candidate=staged(args.candidate,"studio-candidate-build-","IPAStudio.exe")
        probe=staged(args.probe,"studio-frames-build-","StudioLaunchProbe.exe")
        previous=read(REPORTS/"host-candidate-quality-20261221-a1/result.json")
        prior=read(REPORTS/"studio-settings-owned-20261221-a2/result.json")
        live=read(REPORTS/"studio-host-quality-20261221-a1/result.json")
        expect_previous=previous["static"]["candidate"]
        formal=previous["formal_unchanged"]
        require(digest(probe)==prior["probe_sha256"] and digest(probe.with_name("StudioOwnedFrameStub.exe"))==
                live["running_resize"]["stub_sha256"],"unknown owned test executable or frame helper")
        def intact():
            require({f:digest(ROOT/f) for f in formal}==formal,"formal file changed")
        intact()
        native=ROOT/expect_previous["runner"]["file"]
        require(digest(native)==expect_previous["runner"]["sha256"] and
                {f:digest(ROOT/f) for f in expect_previous["runner"]["normal_sources"]}==
                expect_previous["runner"]["normal_sources"],"retained standard native no longer matches its source evidence")
        cache=candidate.parent/"CMakeCache.txt"
        require(config(cache,"CMAKE_BUILD_TYPE")=="Release" and config(cache,"IPA_STUDIO_LAUNCH_PROBE")=="OFF",
                "not an ordinary Release Studio candidate")
        ordinary=pe(candidate)
        ordinary["normal_sources"]=compilation(candidate,"IPAStudio.dir",
             ["src/studio/main.cpp","src/studio/settings.cpp","src/studio/run_feedback.cpp","src/studio/window.cpp"])
        require(ordinary["sha256"] not in (formal[FORMAL_STUDIO],expect_previous["Studio"]["sha256"]),
                "new Studio must differ from formal and preceding candidate artifacts")
        prior_card=read(REPORTS/"studio-settings-card-owned-20261221-final2/result.json")
        prior_reveal=read(REPORTS/"studio-reveal-owned-20261221-fixed2/result.json")
        require(ordinary["normal_sources"]["src/studio/settings.cpp"]==prior_reveal["production_settings_sha256"],
                "ordinary settings module differs from the source exercised by the fixes")
        report["static"]={"new_standard_studio":ordinary,"prior_standard_studio":expect_previous["Studio"],
                          "reused_standard_native":expect_previous["runner"],"formal_studio":previous["static"]["formal"]["Studio"],
                          "formal_native":previous["static"]["formal"]["runner"]}
        save_report(receipt,report)

        def run(label,command,cwd,env):
            with (out/(label+".stdout")).open("xb") as stdout,(out/(label+".stderr")).open("xb") as stderr:
                run=subprocess.run(command,cwd=cwd,env=env,stdout=stdout,stderr=stderr,timeout=105,
                        creationflags=subprocess.CREATE_NO_WINDOW|subprocess.IDLE_PRIORITY_CLASS)
            report["checks"][label]={"exit":run.returncode}
            save_report(receipt,report)
            require(run.returncode==0,f"{label} failed (see preserved logs)")

        base_env={k:v for k,v in os.environ.items() if not k.upper().startswith(("IPA_","QT_"))}
        for name,mode,file,expected in (
                ("card","--observe-owned-settings-card","owned-settings-card.json",prior_card["observation"]),
                ("reveal","--inspect-owned-save-reveal","owned-save-reveal.json",prior_reveal["dispatch_counts"])):
            phase=out/name;phase.mkdir()
            work,tmp,ipa=prepare(phase)
            (work/"src").mkdir()
            shutil.copyfile(ROOT/"src/display_profiles.json",work/"src/display_profiles.json")
            env=base_env|{"QT_QPA_PLATFORM":"offscreen","QT_PLUGIN_PATH":str(QT/"plugins"),
                          "TEMP":str(tmp),"TMP":str(tmp),"PATH":str(QT/"bin")+os.pathsep+base_env["PATH"]}
            run(name,[probe,work,ipa,mode],work,env)
            got=read(work/file)
            require(got==expected,f"{name} differs from fix confirmation")
            report["checks"][name].update(got)
        tmp=out/"tmp";tmp.mkdir()
        env=base_env|{"TEMP":str(tmp),"TMP":str(tmp)}
        suffix=out.name.removeprefix("studio-settings-candidate-owned-")
        selections=(
            ("display","verify_studio_display_settings.py","studio-display-owned-candidate-",("--expect","fixed"),
             "trials","studio-display-owned-20261221-settings-final2"),
            ("recovery","verify_studio_launch_recovery.py","studio-recovery-owned-candidate-",("--expect","fixed"),
             "cases","studio-recovery-owned-20261221-settings-final2"),
            ("in-flight","verify_owned_studio_frames.py","studio-frames-owned-candidate-settings-",("--running-size",),
             "captures","studio-frames-owned-20261221-settings-final2"),
            ("install","verify_studio_install_manifest.py","studio-manifest-owned-candidate-",(),
             "cases","studio-manifest-owned-quality-a1-install-manifest"),
        )
        for label,script,prefix,opts,key,reference in selections:
            where=REPORTS/(prefix+suffix)
            run(label,[sys.executable,"-B",ROOT/"tests"/script,"--probe",probe,"--out",where,*opts],ROOT,env)
            p=where/"result.json"
            actual=read(p); old=read(REPORTS/reference/"result.json")
            if label=="install":
                # The underlying fixture checks its own archive unchanged.
                # ZIP timestamps can differ across separate authored archives.
                stable=lambda rows:[{k:v for k,v in row.items() if k!="ipa_sha256"} for row in rows]
                require(stable(actual[key])==stable(old[key]),"ordinary installed metadata/resources changed")
            else:
                require(actual[key]==old[key],f"{label} outcomes differ from prior safe fixture")
            if label=="in-flight":
                require(actual["ui"]==old["ui"] and actual["ui"]["save_marker_unchanged"],
                        "running session dimensions or fixture save changed")
                report["checks"][label]["verified_bytes"]=actual["verified_bytes"]
            report["checks"][label]["evidence"]=rel(p)
        intact()
        require(digest(candidate)==ordinary["sha256"] and digest(native)==expect_previous["runner"]["sha256"],
                "staged artifacts changed")
        report["formal_unchanged"]=formal
        report["passed"]=True
        save_report(receipt,report)
        print("PASS new normal Studio and four adjacent fixture groups; probe only, no guest or release execution.")
        print("New Studio SHA-256:",ordinary["sha256"])
    except Exception as error:
        report["failure"]=str(error)
        save_report(receipt,report)
        raise


if __name__=="__main__":
    main()
