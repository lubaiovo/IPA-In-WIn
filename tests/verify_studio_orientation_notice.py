"""Compare an owned IPA's normal orientation metadata with the visible Studio launch hint."""
import argparse
import json
import os
from pathlib import Path
import plistlib
import shutil
import subprocess
from zipfile import ZIP_DEFLATED, ZipFile, ZipInfo

from verify_owned_counter_journey import ROOT, QT, REPORTS, digest, no_reparse, require, write_json

KEY = "UISupportedInterfaceOrientations"
P = "UIInterfaceOrientationPortrait"
U = "UIInterfaceOrientationPortraitUpsideDown"
R = "UIInterfaceOrientationLandscapeRight"
L = "UIInterfaceOrientationLandscapeLeft"
# Expected scene-orientation values in the three main test configurations.
FIXTURES = {
    "portrait": ({KEY:[P]}, (1,1,1)),
    "flexible": ({KEY:[L,P]}, (4,1,4)),
    "phone-variant": ({KEY:[R,P], KEY+"~iphone":[P]}, (1,1,3)),
    "pad-variant": ({KEY:[P], KEY+"~ipad":[L]}, (1,1,4)),
    "landscape": ({KEY:[R]}, (3,3,3)),
    "unspecified": ({}, (3,1,3)),
    "upside-first": ({KEY:[U,P]}, (2,2,2)),
}
CONFIGS = (("custom","landscape",413,903),("custom","portrait",413,903),("ipad","landscape",834,1194))


def cases(probe, output, expect, scenario):
    profile, orientation, short, long = CONFIGS[scenario]
    output.mkdir()
    work,temp,ipadir=output/"library",output/"tmp",output/"inert"
    (work/"app"/"apps").mkdir(parents=True)
    (work/"src").mkdir()
    (work/".studio-launch-fixture").touch()
    temp.mkdir()
    ipadir.mkdir()
    catalog=ROOT/"src"/"display_profiles.json"
    no_reparse(catalog)
    shutil.copyfile(catalog,work/"src"/catalog.name)
    dims=dict(profile=profile,orientation=orientation,width=903,height=413)
    cfg=work/"app"/"settings.json"
    write_json(cfg,dims)
    save=work/"app"/"owned-save"
    save.mkdir()
    marker=save/"owned-save.txt"
    marker.write_bytes(b"Inert test save must remain intact.\n")
    prefs=work/"app"/"studio.json"
    write_json(prefs,dict(network=False,deviceState=save.as_posix()))
    official_pair=[digest(p) for p in (cfg,prefs,marker)]
    packages=[]
    xml_fmt,bin_fmt=plistlib.FMT_XML,plistlib.FMT_BINARY
    for i,(key,(fields,_)) in enumerate(FIXTURES.items()):
        pkg=ipadir/f"Owned-{key}.ipa"
        packages.append(pkg)
        info=dict(CFBundleIdentifier="dev.ipaworkbench.orientation."+key,CFBundleExecutable="Inert",
                  CFBundleDisplayName="Owned orientation "+key,CFBundlePackageType="APPL",
                  CFBundleVersion="1",CFBundleShortVersionString="1.0",CFBundleSupportedPlatforms=["iPhoneOS"],
                  **fields)
        with ZipFile(pkg,"x",ZIP_DEFLATED) as z:
            for leaf,data in (("Info.plist",plistlib.dumps(info,fmt=bin_fmt if i%2 else xml_fmt)),
                              ("Inert",b"Data only: deliberately no application executable code.\n")):
                z.writestr(ZipInfo("Payload/OwnedOrientation.app/"+leaf,(2024,1,2,3,4,6)),
                           data,compress_type=ZIP_DEFLATED)
    old=[digest(p) for p in packages]
    env={k:v for k,v in os.environ.items() if not k.upper().startswith(("IPA_","QT_"))}
    env.update(QT_QPA_PLATFORM="offscreen",QT_PLUGIN_PATH=str(QT/"plugins"),TEMP=str(temp),TMP=str(temp))
    env["PATH"]=str(QT/"bin")+os.pathsep+env["PATH"]
    with (output/"studio.log").open("xb") as log:
        r=subprocess.run([str(probe),str(work),str(packages[0]),"--inspect-launch-orientation",*map(str,packages[1:])],
                         cwd=work,stdout=log,stderr=subprocess.STDOUT,env=env,timeout=60,
                         creationflags=subprocess.CREATE_NO_WINDOW)
    require(r.returncode==0,f"{profile}/{orientation}: Studio probe failed ({r.returncode}), see studio.log")
    receipt=json.loads((work/"owned-launch-orientation.json").read_bytes())
    require(receipt["guest_started"] is False and len(receipt["results"])==len(FIXTURES)
            and not (work/"launch.json").exists() and not (work/"app"/"logs").exists()
            and not (work/".build"/"native-guest").exists(),
            "no-guest boundary failed or a fixture was missing")
    require([digest(p) for p in (cfg,prefs,marker)]==official_pair and [digest(p) for p in packages]==old,
            "original configurations, fixture saves or IPA bytes changed")
    for row in receipt["results"]:
        key=row["id"].removeprefix("dev.ipaworkbench.orientation.")
        actual=FIXTURES[key][1][scenario]
        native=row["native"]
        w,h=(long,short) if actual>=3 else (short,long)
        mismatch=(orientation=="landscape") != (actual>=3)
        require((native["orientation"],native["width"],native["height"])==(actual,w,h) and row["enabled"],
                f"{profile}/{orientation}/{key}: changed native behavior or disabled launch")
        require(row["visible"]==(expect=="fixed" and mismatch),f"{profile}/{orientation}/{key}: incorrect notice {row}")
        if row["visible"]:
            effective="横屏" if actual>=3 else "竖屏"
            requested="横屏" if orientation=="landscape" else "竖屏"
            require(effective+"打开" in row["label"] and "仍为"+requested in row["label"]
                    and row["label"]==row["button_tip"],"notice doesn't distinguish the actual and configured axes")
        else:
            require(not row["label"] and not row["button_tip"],"an earlier or irrelevant notice is still present")
        row["axis_mismatch"]=mismatch
    return dict(profile=profile,orientation=orientation,unchanged_settings_prefs_and_save=True,
                packages=dict(zip(FIXTURES,old)),results=receipt["results"])


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("--probe",type=Path,required=True)
    p.add_argument("--out",type=Path,required=True)
    p.add_argument("--expect",choices=("baseline","fixed"),required=True)
    a=p.parse_args()
    require(os.name=="nt","Windows offscreen Studio fixture")
    probe,out=a.probe.absolute(),a.out.absolute()
    require(out.parent==REPORTS and out.name.startswith("studio-orientation-owned-") and
            probe.name=="StudioLaunchProbe.exe" and probe.is_relative_to(REPORTS),
            "use a staged Studio probe and new orientation report location")
    for p in (ROOT,ROOT/".build",REPORTS,ROOT/"src",probe,probe.with_name("DisplaySettingsFileProbe.exe")):
        no_reparse(p)
    for p in probe.parents:
        if p==REPORTS:
            break
        no_reparse(p)
    out.mkdir(exist_ok=False)
    groups=[cases(probe,out/f"case-{i}",a.expect,i) for i in range(len(CONFIGS))]
    shown=sum(row["visible"] for grp in groups for row in grp["results"])
    warnings=sum(row["axis_mismatch"] for grp in groups for row in grp["results"])
    write_json(out/"result.json",dict(scope="owned_studio_launch_orientation_notice",passed=True,
               guest_started=False,expect=a.expect,probe_sha256=digest(probe),
               reader_sha256=digest(probe.with_name("DisplaySettingsFileProbe.exe")),
               shown=shown,needed=warnings,groups=groups))
    print(f"{a.expect}: 21 ordinary metadata/setting pairs, {warnings} fallback axes, {shown} visible hints, no guest")


if __name__=="__main__":
    main()
