"""Static Release candidate comparison with separate owned Windows host probes.

The two ordinary binaries are never spawned. Logs and partial receipts survive
any failing phase. Fixture workspaces stay inside this project's report tree.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys


ROOT=Path(__file__).resolve().parents[1]
REPORTS=ROOT/".build"/"reports"
FORMAL_STUDIO="app/IPAStudio/IPAStudio.exe"
FORMAL_RUNNER=".build/native/Release/ipa-runner.exe"
FORMAL_SHIM=".build/native-guest/IPAShim.dylib"


def require(condition, reason):
    if not condition:
        raise RuntimeError(reason)


def plain(path):
    require(not path.is_symlink() and not path.is_junction(), f"redirected path: {path.name}")


def staged(path, prefix, filename):
    path=path.absolute()
    require(path.parent.parent==REPORTS and path.parent.name.startswith(prefix)
            and path.name==filename and path.is_file(), f"expected staged {filename}")
    for p in (path.parent,path):
        plain(p)
    return path


def read(path):
    plain(path)
    return json.loads(path.read_text(encoding="utf8"))


def hash_bytes(b): return hashlib.sha256(b).hexdigest()
def digest(p):
    with p.open("rb") as stream:
        return hashlib.file_digest(stream,"sha256").hexdigest()


def rel(p):
    return p.relative_to(ROOT).as_posix()


def pe(path):
    plain(path)
    with path.open("rb") as f:
        dos=f.read(64)
        require(dos[:2]==b"MZ",f"missing PE at {path.name}")
        f.seek(struct.unpack_from("<I",dos,60)[0])
        coff=f.read(24)
        require(coff[:4]==b"PE\0\0",f"missing PE header at {path.name}")
        machine,sections,stamp,_,_,size,flags=struct.unpack_from("<HHIIIHH",coff,4)
        require(size>=70,f"short PE optional header at {path.name}")
        optional=f.read(size)
    magic=struct.unpack_from("<H",optional,0)[0]
    subtype=struct.unpack_from("<H",optional,68)[0]
    require(machine==0x8664 and magic==0x20b,f"expected x86-64 PE32+: {path.name}")
    return {"file":rel(path),"sha256":digest(path),"bytes":path.stat().st_size,"coff_timestamp":stamp,
            "machine":"x86-64","subsystem":{2:"windows_gui",3:"windows_console"}.get(subtype,str(subtype)),
            "sections":sections,"dll":bool(flags&0x2000)}


def config(path, key):
    plain(path)
    for line in path.read_text(encoding="utf8").splitlines():
        if line.startswith(key+":"):
            return line.partition("=")[2]
    return None


def compilation(candidate, target, files):
    path=candidate.parent/"compile_commands.json"
    rows=read(path)
    matches={}
    for wanted in files:
        hits=[r for r in rows if Path(r["file"]).resolve()==(ROOT/wanted).resolve()
              and target in r["command"]]
        require(len(hits)==1,f"expected that {wanted} reached the ordinary {target} build")
        require("IPA_OWNED_" not in hits[0]["command"] and "IPA_STUDIO_LAUNCH_PROBE" not in hits[0]["command"],
                f"test flags in candidate {wanted}")
        matches[wanted]=digest(ROOT/wanted)
    return matches


def save_report(path, report):
    temp=path.with_suffix(".tmp")
    with temp.open("x",encoding="utf8") as f:
        json.dump(report,f,ensure_ascii=False,indent=2)
    temp.replace(path)


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("--studio",type=Path,default=REPORTS/"studio-candidate-build-20261221-quality-a1/IPAStudio.exe")
    p.add_argument("--native-build",type=Path,default=REPORTS/"native-candidate-build-20261221-quality-a1")
    p.add_argument("--studio-probe",type=Path,default=REPORTS/"studio-frames-build-20261221-quality-pair/StudioLaunchProbe.exe")
    p.add_argument("--studio-receipt",type=Path,default=REPORTS/"studio-candidate-owned-quality-a1/result.json")
    p.add_argument("--out",type=Path,required=True)
    a=p.parse_args()
    out=a.out.absolute()
    require(out.parent==REPORTS and re.fullmatch(r"host-candidate-quality-[a-z0-9-]+",out.name),"fresh dedicated report name")
    for x in (ROOT,ROOT/".build",REPORTS):
        plain(x)
    out.mkdir(exist_ok=False)
    result={"passed":False,"candidate_executed":False,"formal_executed":False,"guest_started":False,
            "scope":"Static normal Release artifacts plus independent staged host lifecycles; not a full IPA acceptance.",
            "checks":{},"static":{}}
    receipt=out/"result.json"
    save_report(receipt,result)
    temp=out/"tmp";temp.mkdir()
    env={k:v for k,v in os.environ.items() if not k.upper().startswith(("IPA_","QT_"))}
    env.update(TEMP=str(temp),TMP=str(temp),TMPDIR=str(temp))

    def step(tag, cwd, args):
        with (out/(tag+".stdout")).open("xb") as f, (out/(tag+".stderr")).open("xb") as err:
            r=subprocess.run(args,cwd=cwd,env=env,stdout=f,stderr=err,timeout=135,
                        creationflags=subprocess.CREATE_NO_WINDOW|subprocess.IDLE_PRIORITY_CLASS)
        result["checks"][tag]={"exit_code":r.returncode}
        save_report(receipt,result)
        require(r.returncode==0,f"failed {tag}")
        return (out/(tag+".stdout")).read_bytes()

    try:
        studio=staged(a.studio,"studio-candidate-build-","IPAStudio.exe")
        native=a.native_build.absolute()
        require(native.parent==REPORTS and native.name.startswith("native-candidate-build-") and native.is_dir(),
                "expected native candidate build path")
        plain(native)
        require(config(studio.parent/"CMakeCache.txt","CMAKE_BUILD_TYPE")=="Release" and
                config(studio.parent/"CMakeCache.txt","IPA_STUDIO_LAUNCH_PROBE")=="OFF",
                "Studio ordinary configuration required")
        probe=staged(a.studio_probe,"studio-frames-build-","StudioLaunchProbe.exe")
        vt_report=read(REPORTS/"owned-av-session-20261221-a1/result.json")
        live_report=read(REPORTS/"studio-host-quality-20261221-a1/result.json")
        store_report=read(REPORTS/"owned-volume-checkpoint-20261221-a1/result.json")
        pointer_previous=REPORTS/"owned-pointer-wake-order-20261221-a1"
        pointer_report=read(pointer_previous/"result.json")
        formal=vt_report["formal_unchanged"]
        require(set(formal)=={FORMAL_STUDIO,FORMAL_RUNNER,FORMAL_SHIM},"unexpected formal scope")
        for f,s in formal.items():
            require(digest(ROOT/f)==s,"retained release changed")
        require(digest(probe)==live_report["running_resize"]["probe_sha256"] and
                digest(probe.with_name("StudioOwnedFrameStub.exe"))==live_report["running_resize"]["stub_sha256"],
                "unrecognized owned offscreen Studio test pair")
        record=a.studio_receipt.absolute()
        require(record.parent.parent==REPORTS and record.parent.name.startswith("studio-candidate-owned-") and
                record.name=="result.json","expected Studio test receipt")
        plain(record.parent)
        studio_receipt=read(record)
        require(studio_receipt["ordinary_candidate_executed"] is False and studio_receipt["guest_started"] is False and
                studio_receipt["builds"]["ordinary_candidate"]==digest(studio) and
                studio_receipt["builds"]["probe"]==digest(probe),"Studio candidate does not match its preceding fixture suite")
        result["checks"]["studio_14"]={"passed":studio_receipt["passed"],"report":rel(record)}
        require(studio_receipt["passed"] is True and len(studio_receipt["checks"])==14,"Studio 14-case suite incomplete")

        built_native=native/"ipa-runner.exe"
        result["static"]={
            "formal":{"Studio":pe(ROOT/FORMAL_STUDIO),"runner":pe(ROOT/FORMAL_RUNNER),
                      "guest_shim":{"file":FORMAL_SHIM,"sha256":formal[FORMAL_SHIM],"candidate_built":False}},
            "candidate":{"Studio":pe(studio)},
        }
        result["static"]["candidate"]["Studio"]["normal_sources"]=compilation(studio,"IPAStudio.dir",
            ["src/studio/main.cpp","src/studio/run_feedback.cpp","src/studio/settings.cpp","src/studio/window.cpp"])
        native_available=built_native.is_file()
        if native_available:
            require(config(native/"CMakeCache.txt","CMAKE_BUILD_TYPE")=="Release" and
                    config(native/"CMakeCache.txt","IPA_EMBED_D3D12_OVERLAY_SHADERS")=="ON",
                    "runner must use normal Release with the default embedded shaders")
            result["static"]["candidate"]["runner"]=pe(built_native)
            result["static"]["candidate"]["runner"]["normal_sources"]=compilation(built_native,"ipa-runner.dir",
                ["native/src/main.cpp","native/src/audio_output.cpp","native/src/vt_paravirt.cpp",
                 "native/src/media_decoder.cpp","native/src/display_settings.cpp","native/src/data_volume.cpp"])
        else:
            res={"available":False}
            for log in ("configure.log","build.log"):
                f=native/log
                if f.is_file():
                    plain(f)
                    res[log]={"file":rel(f),"sha256":digest(f)}
            result["static"]["candidate"]["runner"]=res
        save_report(receipt,result)

        # Only the previously verified owned probe binaries execute.
        av=staged(REPORTS/"owned-av-session-build-20261221-a1/owned-av-session-win-probe.exe",
                  "owned-av-session-build-","owned-av-session-win-probe.exe")
        storage=staged(REPORTS/"owned-volume-checkpoint-build-20261221-fixed/owned-data-volume-win-probe.exe",
                       "owned-volume-checkpoint-build-","owned-data-volume-win-probe.exe")
        pointer=staged(REPORTS/"owned-pointer-wake-build-20261221-a1/pointer-motion-probe.exe",
                       "owned-pointer-wake-build-","pointer-motion-probe.exe")
        require(digest(av)==vt_report["probe_sha256"] and digest(storage)==store_report["result"]["candidate_sha256"],
                "unrecognized owned A/V or save probe")
        known=next((r for r in pointer_report["runs"] if r.get("args")==["--verify-pointer-wake-order"]
                    and r.get("code")==0 and r.get("binary_sha256")==digest(pointer)),None)
        require(known is not None,"unrecognized owned pointer probe")
        av_text=step("av",temp,[av,"--verify-av-session"])
        require(av_text.decode("ascii").splitlines()==vt_report["trace"],"A/V trace differed from known checks")
        result["checks"]["av"].update(vt_report["combined"])
        motion=step("pointer",temp,[pointer,"--verify-pointer-wake-order"])
        require(hash_bytes(motion)==known["stdout_sha256"],"pointer backlog summary differed from known checks")
        result["checks"]["pointer"].update(pointer_report["totals"])

        suffix=out.name.removeprefix("host-candidate-quality-")
        frame_stage=REPORTS/("studio-frames-owned-candidate-"+suffix)
        step("running_resize",ROOT,[sys.executable,"-B",ROOT/"tests/verify_owned_studio_frames.py",
                                    "--probe",probe,"--out",frame_stage,"--running-size"])
        frame_receipt=read(frame_stage/"result.json")
        require(frame_receipt==live_report["running_resize"],"owned live resize differs from earlier run")
        result["checks"]["running_resize"].update({"report":rel(frame_stage/"result.json"),
                                                  "verified_bytes":frame_receipt["verified_bytes"]})
        store_name="owned-volume-gate-candidate-"+suffix
        step("storage",ROOT,[sys.executable,"-B",ROOT/"tests/verify_owned_storage_gate.py",
                             "--probe",storage,"--stage",store_name])
        sreport=REPORTS/store_name/"result.json"
        require(read(sreport)==store_report["result"],"owned storage gate differs from earlier run")
        result["checks"]["storage"].update({"report":rel(sreport),"equal_to_prior":True})

        result["probe_identity"]={"studio":digest(probe),"av":digest(av),"pointer":digest(pointer),"storage":digest(storage)}
        result["formal_unchanged"]={f:digest(ROOT/f) for f in formal}
        require(result["formal_unchanged"]==formal,"formal files changed")
        for name,c in result["static"]["candidate"].items():
            if c.get("sha256"):
                require(digest(ROOT/c["file"])==c["sha256"] and c["sha256"]!=formal[
                    FORMAL_STUDIO if name=="Studio" else FORMAL_RUNNER],"candidate was replaced or is not distinct")
        result["candidate_ready_for_offline_scope"]=native_available
        if not native_available:
            raise RuntimeError("standard native candidate build unavailable; see saved build logs and passing offline checks")
        result["passed"]=True
        save_report(receipt,result)
        print("PASS standard Studio and native Release static identities; 14 Studio fixture groups and A/V, pointer, live resize, and storage gates.")
    except Exception as error:
        result["failure"]=str(error)
        save_report(receipt,result)
        raise


if __name__=="__main__":
    main()
