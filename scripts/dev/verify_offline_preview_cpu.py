"""Recheck two already-built CPU preview probes (x64 SSE2 and forced scalar)."""
from __future__ import annotations

import argparse
import os
from pathlib import Path
import re
import subprocess

from verify_host_graphics import HIDDEN, ROOT, as_text, checkpoint, file_sha256, project_paths, unchanged, utc

FORMATS = (
    "[capture-preview-cpu] fp16 pixels=65536 channel_codes=262144 anchors=14",
    "[capture-preview-cpu] rgb10 pixels=4096 channel_codes=16384 alpha_levels=4 byte_anchors=2",
    "[capture-preview-cpu] passthrough=4 invalid_shapes=7",
    "CPU frame preview: exact synthetic bytes and size guards verified; no graphics device",
)
PATH_FINISH = "CPU RGB10 runtime path: complete output and preserved outside bytes verified"
VARIANTS = ("sse2", "scalar-lut")
MODES = (("formats", ()), ("path", ("--verify-rgb10-runtime-path",)))


def expected_path(variant):
    return f"[preview-rgb10-runtime] path={variant} lengths=1..17 group_tail_and_offset_guards=ok"


def evidence_issue(variant, check, stdout, stderr):
    expect = FORMATS if check == "formats" else (expected_path(variant), PATH_FINISH)
    if stderr:
        return "unexpected standard error"
    if tuple(stdout.splitlines()) != expect:
        return "unexpected format or wrong CPU path evidence"
    return None


def run_suite(probes, out, repeats=3, timeout=20, *, invoke=subprocess.run, progress=lambda _entry: None):
    artifacts = {variant: (path.resolve(strict=True), digest.lower()) for variant,(path,digest) in probes.items()}
    if set(artifacts) != set(VARIANTS) or len({p for p,d in artifacts.values()}) != 2:
        raise ValueError("expected distinct staged x64/default and forced scalar probes")
    if len({d for p,d in artifacts.values()}) != 2:
        raise ValueError("the two CPU preview probes must have distinct SHA-256 values")
    for variant, (probe,digest) in artifacts.items():
        if file_sha256(probe) != digest:
            raise ValueError(f"{variant} probe SHA-256 does not match the supplied candidate")

    out.mkdir(exist_ok=False)
    temp = out/"temp"
    temp.mkdir()
    dst = out/"result.json"
    env = {k:v for k,v in os.environ.items() if not k.upper().startswith("IPA_")}
    scratch = {variant: temp/variant for variant in VARIANTS}
    for directory in scratch.values():
        directory.mkdir()
    report = dict(schema=1,suite="offline-CPU-preview",
                  probes={v:dict(path=str(p),sha256=d) for v,(p,d) in artifacts.items()},
                  planned_checks=2*len(MODES)*repeats, repeats=repeats, timeout_seconds=timeout,
                  complete=False, passed=False, pending=None, checks=[], started_utc=utc(),
                  scope="synthetic CPU pixels only", device_verified=False)
    checkpoint(dst,report)

    def same():
        return all(unchanged(p,d) for p,d in artifacts.values())

    for variant in VARIANTS:
        probe,_ = artifacts[variant]
        work = scratch[variant]
        child_env = dict(env,TEMP=str(work),TMP=str(work),TMPDIR=str(work))
        for trial in range(1,repeats+1):
            for check,args in MODES:
                if not same():
                    report.update(blocker="preview probe changed before next check", probes_unchanged=False,
                                  finished_utc=utc())
                    checkpoint(dst,report)
                    return report
                log=out/f"{variant}-{trial}-{check}.log"
                report["pending"]=dict(variant=variant,trial=trial,check=check,argument=list(args),log=log.name)
                checkpoint(dst,report)
                code, stdout, stderr, failure=None,"","",None
                try:
                    p=invoke([str(probe),*args],cwd=work,env=child_env,timeout=timeout,capture_output=True,
                             encoding="utf-8",errors="replace",creationflags=HIDDEN)
                    code,stdout,stderr=p.returncode, as_text(p.stdout), as_text(p.stderr)
                    failure="nonzero exit" if code!=0 else evidence_issue(variant,check,stdout,stderr)
                except subprocess.TimeoutExpired as ex:
                    stdout,stderr,failure=as_text(ex.stdout),as_text(ex.stderr),"process timeout"
                except OSError as ex:
                    stderr,failure=str(ex),"could not start probe"
                except KeyboardInterrupt:
                    report["interrupted_utc"]=utc()
                    checkpoint(dst,report)
                    raise
                with log.open("x",encoding="utf-8",newline="\n") as f:
                    f.write(f"exit_code={code}\nfailed={failure}\n[stdout]\n{stdout}\n[stderr]\n{stderr}\n")
                    f.flush()
                    os.fsync(f.fileno())
                row=dict(report["pending"],exit_code=code,passed=failure is None,failure=failure)
                report["checks"].append(row)
                report["pending"]=None
                checkpoint(dst,report)
                progress(row)

    unchanged_at_end=same()
    report.update(probes_unchanged=unchanged_at_end,complete=True,finished_utc=utc(),
                  passed=unchanged_at_end and len(report["checks"])==report["planned_checks"]
                  and all(check["passed"] for check in report["checks"]))
    if not unchanged_at_end:
        report["blocker"]="preview probe changed before report completion"
    checkpoint(dst,report)
    return report


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--default-probe",type=Path,required=True)
    parser.add_argument("--default-sha256",required=True)
    parser.add_argument("--scalar-probe",type=Path,required=True)
    parser.add_argument("--scalar-sha256",required=True)
    parser.add_argument("--out",type=Path)
    parser.add_argument("--repeat",type=int,default=3,choices=range(1,6))
    parser.add_argument("--timeout",type=int,default=20)
    args=parser.parse_args()
    if not 1<=args.timeout<=120:
        parser.error("--timeout must be 1–120 seconds")
    for digest in (args.default_sha256,args.scalar_sha256):
        if not re.fullmatch(r"[a-fA-F0-9]{64}",digest):
            parser.error("supply the known full SHA-256 of both staged probes")
    try:
        settings=dict(probe_prefix="frame-preview-cpu-probe",report_prefix="offline-preview-cpu")
        vector,out=project_paths(ROOT,args.default_probe,args.out,**settings)
        scalar,_=project_paths(ROOT,args.scalar_probe,out,**settings)
        print(f"Reports: {out}",flush=True)
        result=run_suite({"sse2":(vector,args.default_sha256),"scalar-lut":(scalar,args.scalar_sha256)},
                         out,args.repeat,args.timeout,
                         progress=lambda p: print(f"{'PASS' if p['passed'] else 'FAIL'} {p['variant']} "
                                                  f"{p['trial']} {p['check']}",flush=True))
    except (ValueError,OSError) as ex:
        parser.exit(2,f"Offline preview: {ex}\n")
    print(f"{sum(q['passed'] for q in result['checks'])}/{result['planned_checks']} checks passed")
    if result.get("blocker"):
        print(result["blocker"])
    return 0 if result["passed"] else 1


if __name__=="__main__":
    raise SystemExit(main())
