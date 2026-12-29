"""Compare actual Studio controls/launch arguments with the native display-file reader."""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess

from verify_owned_counter_journey import ROOT, QT, REPORTS, digest, no_reparse, require, write_json
from verify_studio_launch_recovery import prepare

EXPECTED = {
    "phone-portrait": (390,844,1,3),
    "custom-tall-portrait": (413,903,1,2),
    "custom-tall-landscape": (903,413,3,2),
    "custom-wide-landscape": (903,413,3,2),
    "custom-wide-portrait": (413,903,1,2),
    "ipad-landscape": (1194,834,3,2),
    "custom-return-landscape": (903,413,3,2),
    "reopen-landscape": (903,413,3,2),
    "reopen-portrait": (413,903,1,2),
}
BASE_MISMATCH = {
    "custom-wide-landscape", "custom-wide-portrait", "custom-return-landscape", "reopen-landscape", "reopen-portrait",
}


def case(probe, reader, output, explicit, expect):
    output.mkdir()
    work,temp,pkg=prepare(output)
    (work/"src").mkdir()
    catalog=ROOT/"src"/"display_profiles.json"
    no_reparse(catalog)
    shutil.copyfile(catalog,work/"src"/catalog.name)
    cfg=work/"app"/"IPAStudio"/"settings.json" if explicit else work/"app"/"settings.json"
    cfg.parent.mkdir(exist_ok=True)
    seed=dict(profile="iphone13",orientation="portrait",width=390,height=844,window_scale=.75,
              refresh_hz=90,unlock_frame_rate=True)
    write_json(cfg,seed)
    original=work/("app/owned-separate-save" if explicit else "app/sandboxes/native-devices/iphone13")
    original.mkdir(parents=True)
    marker=original/"owned-save.txt"
    marker.write_bytes(b"Owned fixture save survives changing the display profile.\n")
    fingerprint=digest(marker)
    state=work/"app"/"studio.json"
    write_json(state,dict(network=False,**({"deviceState":original.as_posix()} if explicit else {})))
    owned_ipa=digest(pkg)
    env={k:v for k,v in os.environ.items() if not k.upper().startswith(("IPA_","QT_"))}
    env.update(QT_QPA_PLATFORM="offscreen",QT_PLUGIN_PATH=str(QT/"plugins"),TEMP=str(temp),TMP=str(temp))
    env["PATH"]=str(QT/"bin")+os.pathsep+env["PATH"]
    rows=[]
    for stage in ("edit","reopen"):
        with (output/(stage+".log")).open("xb") as log:
            process=subprocess.run([str(probe),str(work),str(pkg),"--display-settings-"+stage],
                                   cwd=work,env=env,stdout=log,stderr=subprocess.STDOUT,timeout=50,
                                   creationflags=subprocess.CREATE_NO_WINDOW)
        require(process.returncode==0,f"{output.name}/{stage}: Qt or native helper failed; see log")
        batch=json.loads((work/f"owned-display-{stage}.json").read_bytes())["rows"]
        require(len(batch)==(7 if stage=="edit" else 2),"incomplete display phase list")
        rows.extend(batch)
        saved=json.loads(state.read_bytes())["deviceState"]
        require(Path(saved).samefile(original) and digest(marker)==fingerprint and digest(pkg)==owned_ipa,
                "original save or inert IPA changed unexpectedly")
    require([r["phase"] for r in rows]==list(EXPECTED),"unexpected display phase order")
    for row in rows:
        phase=row["phase"]
        w,h,axis,scale=EXPECTED[phase]
        native=row["launcher"]
        require(native==dict(width=w,height=h,orientation=axis,screen_scale=scale,refresh=90,
                             window_scale=.75,unlock=True),f"{phase}: production reader mismatch {native}")
        preview=(row["preview_width"],row["preview_height"])
        same_axis=(preview[0]>preview[1])==(w>h)
        ratio_matches=same_axis and abs((preview[0]/preview[1])/(w/h)-1)<.06
        row["preview_matches"]=ratio_matches
        require(row["native_save_stable"] and ratio_matches==(expect=="fixed" or phase not in BASE_MISMATCH),
                f"{phase}: preview {preview} vs runner {w}x{h}")
        if phase=="custom-wide-landscape":
            p=row["portrait_only"]
            require((p["width"],p["height"],p["orientation"])==(413,903,1),"app portrait fallback changed")
        if phase=="ipad-landscape":
            p=row["ipad_override"]
            require((p["width"],p["height"],p["orientation"])==(1194,834,4),"iPad landscape override changed")
    possible=work/"app"/"sandboxes"/"native-devices"
    require(sorted(p.name for p in possible.iterdir())==["iphone13"] if not explicit else not possible.exists(),
            "display settings created an alternate device store")
    require(not (work/"launch.json").exists() and not (work/".build"/"native-guest").exists() and
            not (work/".build"/"dyld-cache").exists(), "no-guest boundary failed")
    return dict(explicit_save=explicit,settings_path=cfg.relative_to(work).as_posix(),
                unchanged_save_sha256=fingerprint,ipa_sha256=owned_ipa,rows=rows)


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("--probe",type=Path,required=True)
    p.add_argument("--out",type=Path,required=True)
    p.add_argument("--expect",choices=("baseline","fixed"),required=True)
    a=p.parse_args()
    require(os.name=="nt","Windows Studio fixture")
    probe,out=a.probe.absolute(),a.out.absolute()
    require(out.parent==REPORTS and out.name.startswith("studio-display-owned-") and
            probe.name=="StudioLaunchProbe.exe" and probe.is_relative_to(REPORTS),
            "use staged probes and a new studio-display-owned-* output directory")
    for directory in (ROOT,ROOT/".build",REPORTS,ROOT/"src"):
        no_reparse(directory)
    for directory in probe.parents:
        if directory==REPORTS:
            break
        no_reparse(directory)
    reader=probe.with_name("DisplaySettingsFileProbe.exe")
    for file in (probe,reader):
        no_reparse(file)
        require(file.is_file(),"a staged display probe is missing")
    out.mkdir(exist_ok=False)
    trials=[case(probe,reader,out/name,explicit,a.expect) for name,explicit in (("shared-default-device",False),
                                                                           ("nested-explicit-device",True))]
    count=sum(not row["preview_matches"] for trial in trials for row in trial["rows"])
    write_json(out/"result.json",dict(scope="owned_display_settings_studio_and_native_parser",passed=True,
              guest_started=False,expect=a.expect,probe_sha256=digest(probe),reader_sha256=digest(reader),
              preview_mismatches=count,trials=trials))
    print(f"{a.expect}: 18 saved/native phases, {count} preview mismatches, 2 persisted original saves, no guest")


if __name__=="__main__":
    raise SystemExit(main())
